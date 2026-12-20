// Host heap around Quick Save: sbrk top (rn_res_stats_snap[31]) and mallinfo before and after each save, then one Quick Load.
//   /usr/bin/lockf -k /tmp/mafia_chrome_$(hostname -s).lock node tools/snap/heap_probe.mjs OUT BUILD QUERY [secondsAfterPlayer=10] [saves=2]
import fs from 'node:fs'; import net from 'node:net'; import { createRequire } from 'node:module'; import { spawn } from 'node:child_process'; import { join } from 'node:path';
import { loadPlaywright, chromeOpts, serveArgs, ROOT as M2ROOT } from '../m2env.mjs';
const pw = loadPlaywright();
const [OUT, build, query, waitS = 10, saves = 2] = process.argv.slice(2), sleep = ms => new Promise(r => setTimeout(r, ms));
fs.rmSync(OUT, { recursive: true, force: true }); fs.mkdirSync(OUT + '/save', { recursive: true });
const free = () => new Promise(r => { const s = net.createServer().listen(0, '127.0.0.1', () => { const p = s.address().port; s.close(() => r(p)); }); });
const port = await free(), log = [];
const srv = spawn('python3', serveArgs({ build, port, saveDir: OUT + '/save' }), { cwd: M2ROOT, stdio: 'ignore' });
const out = { build, query, saves: [] }; let ctx;
const dead = setTimeout(() => { console.log('TIMEOUT'); try { srv.kill(); } catch {} process.exit(2); }, 170000);
try {
  await sleep(2500);
  ctx = await pw.chromium.launchPersistentContext(join(OUT, 'profile'), chromeOpts({ headless: true, viewport: { width: 1280, height: 760 }, args: ['--enable-unsafe-webgpu', '--ignore-gpu-blocklist', '--use-angle=metal', '--mute-audio', '--autoplay-policy=no-user-gesture-required', '--disable-background-timer-throttling', '--disable-renderer-backgrounding'] }));
  const page = ctx.pages()[0]; page.on('console', m => log.push(m.text()));
  const presents = () => page.evaluate(() => snapPresents()), fps = async ms => { const a = await presents(); await sleep(ms); return +(((await presents()) - a) / ms * 1000).toFixed(1); };
  const player = () => page.evaluate(() => rnLua('local p=game.game:GetActivePlayer() local v=p and p:GetPos() return v and string.format("%.1f %.1f %.1f",v.x,v.y,v.z) or "no"')).then(r => r?.out || 'err ' + r?.err, e => 'n/a');
  const MiB = x => +(x / 1048576).toFixed(1);
  const heap = () => page.evaluate(() => { const M = rnModule, s = new Uint32Array(M.HEAPU8.buffer, M._rn_res_stats_snap() >>> 0, 32), h = new Uint32Array(M.HEAPU8.buffer, M._rn_host_mem() >>> 0, 8); return { sbrk: s[31], inuse: h[5], freeIn: h[6], arena: h[7] }; }).then(h => ({ sbrkMiB: MiB(h.sbrk), sbrk: h.sbrk, inuseMiB: MiB(h.inuse), freeInMiB: MiB(h.freeIn), arenaMiB: MiB(h.arena) }));
  await page.goto(`http://127.0.0.1:${port}/${query}`, { waitUntil: 'commit' });
  for (let i = 0; !/\d\.\d/.test(await player()); i++) { if (i > 100) throw Error('no player'); await sleep(1000); }
  await sleep(waitS * 1000); out.before = { fps: await fps(2000), heap: await heap() };
  for (let k = 0; k < +saves; k++) {
    let ok = false;
    for (let t = 0; t < 4 && !ok; t++) { const n = log.length; await page.evaluate(() => rnSnap.quickSave()); for (let i = 0; i < 60 && !log.slice(n).some(l => /wrote OPFS snap\/quick|giving up|timed out|write failed/.test(l)); i++) await sleep(250); ok = log.slice(n).some(l => /wrote OPFS/.test(l)); if (!ok) await sleep(1500); }
    out.saves.push({ ok, heap: await heap(), line: log.filter(l => /snap: saved/.test(l)).at(-1) });
  }
  out.stepMiB = +(out.saves[0].heap.sbrkMiB - out.before.heap.sbrkMiB).toFixed(1);
  out.afterSave = { fps: await fps(2000) };
  const n = log.length, nav = page.waitForNavigation({ waitUntil: 'commit', timeout: 60000 }); await page.evaluate(() => { rnSnap.quickLoad(); }); await nav;
  for (let i = 0; i < 120 && !log.slice(n).some(l => /First Present/.test(l)); i++) await sleep(250);
  const series = []; for (let i = 0; i < 4; i++) series.push(await fps(1000));
  out.load = { series, restored: log.slice(n).find(l => /snap: restored/.test(l)), heap: await heap() };
} catch (e) { out.error = String(e); }
out.sections = log.filter(l => /snap: section/.test(l)).slice(0, 11);
fs.writeFileSync(OUT + '/heap.json', JSON.stringify(out, null, 1)); fs.writeFileSync(OUT + '/console.log', log.join('\n'));
console.log(JSON.stringify(out, null, 1));
clearTimeout(dead); try { await ctx?.close(); } catch {} srv.kill(); process.exit(0);
