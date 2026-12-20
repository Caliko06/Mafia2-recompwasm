#!/usr/bin/env node
// Save, reload with Quick Load and Quick Resume, on one origin and one profile, across two builds that share a wasm (only web/ differs):
//   /usr/bin/lockf -k /tmp/mafia_chrome_$(hostname -s).lock node tools/snap/roundtrip_ab.mjs --out DIR [--query '?chapter=free.1&preset=perf'] A=<build> B=<build>
// A boots and Quick Saves; A loads it; B loads it (A's file in B); B boots, Quick Saves and saves the tab-hidden Quick Resume; B resumes it; A
// resumes it (B's file in A). Per load: the hash the host checked, the time to First Present, the longest task of the page, the renderer's peak, a shot.
import { createRequire } from 'node:module';
import { execFileSync, spawn } from 'node:child_process';
import { tmpdir } from 'node:os';
import { loadPlaywright, chromeOpts, serveArgs } from '../m2env.mjs';
import { fileURLToPath } from 'node:url';
import path from 'node:path';
import fs from 'node:fs';
import net from 'node:net';
const opt = { out: '', query: '?chapter=free.1&preset=perf' }, arms = {};
for (let a = process.argv.slice(2), i = 0; i < a.length; i++) if (a[i].startsWith('--')) opt[a[i].slice(2)] = a[++i]; else { const k = a[i].indexOf('='); arms[a[i].slice(0, k)] = a[i].slice(k + 1); }
if (!opt.out || !arms.A || !arms.B) { console.error('usage: roundtrip_ab.mjs --out DIR A=<build> B=<build>'); process.exit(2); }
const { chromium } = loadPlaywright(), ROOT = path.join(path.dirname(fileURLToPath(import.meta.url)), '../..'), sleep = ms => new Promise(r => setTimeout(r, ms));
fs.mkdirSync(opt.out, { recursive: true });
const C = path.join(opt.out, 'ru.c'), RU = path.join(opt.out, 'ru');
fs.writeFileSync(C, '#include <libproc.h>\n#include <stdio.h>\n#include <stdlib.h>\nint main(int c, char **v) { double t = 0; for (int i = 1; i < c; i++) { struct rusage_info_v2 r; if (!proc_pid_rusage(atoi(v[i]), RUSAGE_INFO_V2, (rusage_info_t *)&r)) t += r.ri_phys_footprint / 1048576.0; } printf("%.0f", t); }'); execFileSync('cc', [C, '-o', RU]);
const port = await new Promise(r => { const s = net.createServer().listen(0, '127.0.0.1', () => { const p = s.address().port; s.close(() => r(p)); }); }), U = `http://127.0.0.1:${port}/`;
const prof = fs.mkdtempSync(path.join(tmpdir(), 'rt-prof-')), save = fs.mkdtempSync(path.join(tmpdir(), 'rt-save-'));
let srv = null, page, log = [], peak = 0, t0 = 0; const R = [];
async function serve(b) {
  if (srv) { srv.kill(); await sleep(500); }
  srv = spawn('python3', serveArgs({ build: b, port, saveDir: save }), { cwd: ROOT, stdio: 'ignore' });
  for (let i = 0; ; i++) { try { if ((await fetch(U)).ok) break; } catch {} if (i > 80) throw Error('no server'); await sleep(250); }
}
const foot = () => { const ids = execFileSync('ps', ['-axww', '-o', 'pid=,command='], { maxBuffer: 1 << 26 }).toString().split('\n').filter(l => l.includes(prof) && /--type=renderer/.test(l)).map(l => l.trim().split(' ')[0]); return ids.length ? +execFileSync(RU, ids).toString() : 0; };
const until = async (re, ms, from = 0) => { for (const t = Date.now(); Date.now() - t < ms;) { peak = Math.max(peak, foot()); const l = log.slice(from).find(x => re.test(x)); if (l) return l; await sleep(60); } throw Error('no ' + re + '\n' + log.slice(-15).join('\n')); };
const shot = async n => { const f = path.join(opt.out, n + '.png'); await page.screenshot({ path: f }); execFileSync('sips', ['-Z', '1000', f], { stdio: 'ignore' }); };
const PROBE = `window.__gap = 0; { let last = performance.now(); const t = () => { const n = performance.now(); window.__gap = Math.max(window.__gap, n - last); last = n; setTimeout(t, 4); }; t(); }
new PerformanceObserver(l => { for (const e of l.getEntries()) (window.__long ||= []).push([Math.round(e.startTime), Math.round(e.duration)]); }).observe({ type: 'longtask', buffered: true });`;
const pos = () => page.evaluate(() => rnLua('local p=game.game:GetActivePlayer() local v=p and p:GetPos() return v and string.format("%.1f %.1f %.1f",v.x,v.y,v.z) or "no"')).catch(e => 'n/a');
const nav = async (arm, how) => {                    // how: url, or a function that reloads the page
  await serve(arms[arm]); await (await page.context().newCDPSession(page)).send('Network.clearBrowserCache');   // the other arm's page must not answer for this one
  const from = log.length; peak = 0; t0 = Date.now();
  if (typeof how === 'string') await page.goto(U + how, { waitUntil: 'commit' }); else await how();
  return from;
};
async function restored(name, arm, from, first) {
  const host = await until(/snap: restored .*hash ok|restore failed|read failed|failed; booting/, 60000, from), fp = await until(/First Present/, 60000, from), ms = Date.now() - t0, pk = peak;
  await sleep(2500); await shot(name); const longs = await page.evaluate(() => (window.__long || []).map(x => x[1]).sort((a, b) => b - a).slice(0, 3));
  const r = { name, arm, host: host.replace(/^.*snap: /, ''), from: first, fp: fp.slice(0, 80), navToPresentMs: ms, rendererPeakMB: pk, longest: longs, fps: await page.evaluate(() => new Promise(r => { const a = snapPresents(), t = performance.now(); setTimeout(() => r(+((snapPresents() - a) / (performance.now() - t) * 1000).toFixed(1)), 3000); })), pos: await pos() };
  console.log(JSON.stringify(r)); R.push(r);
}
const done = async (slot, arm, how, go) => {
  const from = log.length, before = foot(); peak = before; await page.evaluate(() => { window.__gap = 0; window.__long = []; }); await go();
  for (let k = 0; /giving up/.test(await until(new RegExp(`wrote OPFS snap/${slot}|OPFS write failed|giving up`), 60000, from + k)) && k < 8; k = log.length - from) { await sleep(5000); await go(); }   // its threads were busy: again
  await sleep(700); const r = { save: slot, arm, how, rendererBeforeMB: before, rendererPeakMB: peak, host: log.slice(from).filter(l => /snap: (saved [a-z]+\.|quiesced|wrote|OPFS)/.test(l)).map(l => l.replace(/^.*snap: /, '')), longest: await page.evaluate(() => Math.max(Math.round(window.__gap), ...(window.__long || []).map(x => x[1]))), pos: await pos() };
  console.log(JSON.stringify(r)); R.push(r);
};
const ctx = await chromium.launchPersistentContext(prof, chromeOpts({ headless: true, viewport: { width: 1280, height: 760 },
  args: ['--enable-unsafe-webgpu', '--ignore-gpu-blocklist', '--use-angle=metal', '--mute-audio', '--autoplay-policy=no-user-gesture-required', '--disable-background-timer-throttling', '--disable-renderer-backgrounding'] }));
try {
  page = ctx.pages()[0]; page.on('console', m => log.push(`${Date.now() - t0} ${m.text()}`)); page.on('pageerror', e => log.push('pageerror ' + e.message)); await page.addInitScript(PROBE);
  const playing = async () => { await until(/First Present/, 60000); for (let i = 0; ; i++) { if (i > 180) throw Error('no player'); if (/\d/.test((await pos())?.out ?? '')) break; await sleep(1000); } await sleep(12000); };
  await nav('A', opt.query); await playing();
  await done('quick', 'A', 'visible', () => page.evaluate(() => rnSnap.quickSave())); await shot('0_saved_A');
  const resume = opt.query.replace(/chapter=[^&]*&?/, ''), reload = () => page.evaluate(() => { rnSnap.quickLoad(); }).catch(() => {});
  await restored('1_A_loads_A', 'A', await nav('A', reload), 'A');
  await restored('2_B_loads_A', 'B', await nav('B', reload), 'A');
  await nav('B', opt.query); await playing(); await sleep(Math.max(0, 32000 - (Date.now() - t0)));   // Quick Resume wants 600 frames and 30 s of page
  await done('quick', 'B', 'visible', () => page.evaluate(() => rnSnap.quickSave()));
  await sleep(1000); await done('resume', 'B', 'hidden', () => page.evaluate(() => { Object.defineProperty(document, 'visibilityState', { value: 'hidden', configurable: true }); document.dispatchEvent(new Event('visibilitychange')); delete document.visibilityState; Object.defineProperty(document, 'visibilityState', { value: 'hidden', configurable: true }); }));
  await restored('3_B_resumes_B', 'B', await nav('B', resume), 'B');
  await restored('4_A_resumes_B', 'A', await nav('A', resume), 'B');
} catch (e) { console.log('FAILED ' + e.message); process.exitCode = 1; } finally {
  fs.writeFileSync(path.join(opt.out, 'result.json'), JSON.stringify(R, null, 1)); fs.writeFileSync(path.join(opt.out, 'console.log'), log.join('\n'));
  await ctx.close().catch(() => {}); srv?.kill(); for (const d of [prof, save]) fs.rmSync(d, { recursive: true, force: true });
}
