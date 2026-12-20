// Boot, Quick Save, Quick Load; if the game stops presenting, name the guest functions its threads spin in and read the physics lock.
//   /usr/bin/lockf -k /tmp/mafia_chrome_$(hostname -s).lock node tools/snap/quickload_probe.mjs OUT BUILD QUERY [secondsAfterPlayer=12] [loads=1]
import fs from 'node:fs'; import net from 'node:net'; import { createRequire } from 'node:module'; import { spawn } from 'node:child_process'; import { join } from 'node:path';
import { loadPlaywright, chromeOpts, serveArgs, ROOT as M2ROOT } from '../m2env.mjs';
const pw = loadPlaywright();
const [OUT, build, query, waitS = 12, loads = 1] = process.argv.slice(2), sleep = ms => new Promise(r => setTimeout(r, ms));
fs.rmSync(OUT, { recursive: true, force: true }); fs.mkdirSync(OUT + '/save', { recursive: true });
const free = () => new Promise(r => { const s = net.createServer().listen(0, '127.0.0.1', () => { const p = s.address().port; s.close(() => r(p)); }); });
const port = await free(), dbg = await free(), prof = join(OUT, 'profile'), log = [];
const srv = spawn('python3', serveArgs({ build, port, saveDir: OUT + '/save' }), { cwd: M2ROOT, stdio: 'ignore' });
const out = { build, query, waitS: +waitS, loads: [] }; let ctx;
try {
  await sleep(2500);
  ctx = await pw.chromium.launchPersistentContext(prof, chromeOpts({ headless: true, viewport: { width: 1280, height: 760 }, args: ['--remote-debugging-port=' + dbg, '--enable-unsafe-webgpu', '--ignore-gpu-blocklist', '--use-angle=metal', '--mute-audio', '--autoplay-policy=no-user-gesture-required', '--disable-background-timer-throttling', '--disable-renderer-backgrounding'] }));
  const page = ctx.pages()[0]; page.on('console', m => log.push(m.text()));
  // PROBE_INIT: a script run before the page's own (PROBE_INIT='Object.defineProperty(navigator,"deviceMemory",{get:()=>8})' is an 8 GB machine to the page)
  if (process.env.PROBE_INIT) await page.addInitScript(process.env.PROBE_INIT);
  await page.addInitScript(() => addEventListener('DOMContentLoaded', () => { window.__toasts = []; const t = document.querySelector('#toast'); if (t) new MutationObserver(() => { const x = t.textContent; if (x && window.__toasts.at(-1) !== x) window.__toasts.push(x); }).observe(t, { childList: true, characterData: true, subtree: true }); }));
  const presents = () => page.evaluate(() => snapPresents()), fps = async ms => { const a = await presents(); await sleep(ms); return +(((await presents()) - a) / ms * 1000).toFixed(1); };
  const player = () => page.evaluate(() => rnLua('local p=game.game:GetActivePlayer() local v=p and p:GetPos() return v and string.format("%.1f %.1f %.1f",v.x,v.y,v.z) or "no"')).then(r => r?.out || 'err ' + r?.err, e => 'n/a');
  await page.goto(`http://127.0.0.1:${port}/${query}`, { waitUntil: 'commit' });
  for (let i = 0; !/\d\.\d/.test(await player()); i++) { if (i > 120) throw Error('no player'); await sleep(1000); }
  await sleep(waitS * 1000); out.before = { fps: await fps(2000), player: await player() };
  for (let t = 0; t < 8; t++) { const n = log.length; await page.evaluate(() => rnSnap.quickSave()); for (let i = 0; i < 80 && !log.slice(n).some(l => /wrote OPFS snap\/quick|giving up|timed out|write failed/.test(l)); i++) await sleep(250); if (log.slice(n).some(l => /wrote OPFS/.test(l))) break; await sleep(2000); }
  out.afterSave = { fps: await fps(2000), toasts: await page.evaluate(() => window.__toasts), deviceMemory: await page.evaluate(() => navigator.deviceMemory), autoRewindOn: await page.evaluate(() => rnSnap.setAutoRewind ? rnSnap.setAutoRewind(true) : 'n/a').catch(e => String(e)) };
  for (let k = 0; k < +loads; k++) {
    const n = log.length, nav = page.waitForNavigation({ waitUntil: 'commit', timeout: 60000 }); await page.evaluate(() => { rnSnap.quickLoad(); }); await nav;
    for (let i = 0; i < 160 && !log.slice(n).some(l => /First Present/.test(l)); i++) await sleep(250);
    const r = { series: [] }; for (let i = 0; i < 6; i++) r.series.push(await fps(1000)); r.player = await player(); out.loads.push(r);
    if (r.series.at(-1) > 1) continue;
    r.frozen = true;
    const at = log.slice(n).map(l => /continue 34: .* esi ([0-9a-f]{8}) edi ([0-9a-f]{8}) ret 10102586/.exec(l)).find(Boolean);
    r.lockAt = at?.[1]; const readLock = () => page.evaluate(p => [...rnModule.HEAPU32.subarray(p >> 2, (p >> 2) + 4)].map(x => x.toString(16)), parseInt(at[1], 16));
    if (at) r.lock = [await readLock(), (await sleep(500), await readLock())];
    // one second of CPU profile per worker
    const t = (await (await fetch(`http://127.0.0.1:${dbg}/json`)).json()).find(x => x.type === 'page'), ws = new WebSocket(t.webSocketDebuggerUrl); await new Promise((a, b) => { ws.onopen = a; ws.onerror = b; });
    let id = 0; const wait = new Map(), kids = [];
    const send = (method, params = {}, sessionId) => new Promise((a, b) => { const i = ++id; const to = setTimeout(() => { wait.delete(i); b(Error('cdp timeout ' + method)); }, 30000); wait.set(i, m => { clearTimeout(to); m.error ? b(Error(m.error.message)) : a(m.result); }); ws.send(JSON.stringify({ id: i, method, params, sessionId })); });
    ws.onmessage = e => { const m = JSON.parse(e.data); if (m.id) { wait.get(m.id)?.(m); wait.delete(m.id); } else if (m.method === 'Target.attachedToTarget') kids.push(m.params); };
    await send('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: false, flatten: true }); await sleep(1500);
    r.threads = [];
    await Promise.all(kids.map(async kid => { try {
      const s = kid.sessionId; await send('Profiler.enable', {}, s); await send('Profiler.start', {}, s); await sleep(1000); const { profile } = await send('Profiler.stop', {}, s);
      const by = new Map(profile.nodes.map(x => [x.id, x])), par = new Map(); for (const x of profile.nodes) for (const c of x.children || []) par.set(c, x.id);
      const cnt = new Map(); for (const x of profile.samples) cnt.set(x, (cnt.get(x) || 0) + 1);
      const top = [...cnt].sort((a, b) => b[1] - a[1]).slice(0, 4).map(([i, c]) => { const st = []; for (let j = i; j; j = par.get(j)) st.push(by.get(j).callFrame.functionName || '(anon)'); return { share: +(c / profile.samples.length).toFixed(2), stack: st.filter(f => f !== '(root)').slice(0, 24) }; });
      if (top[0] && !/^\((idle|program)\)$/.test(top[0].stack[0])) r.threads.push({ url: kid.targetInfo.title || kid.targetInfo.url, top });
    } catch (e) { r.threads.push({ url: kid.targetInfo.url, err: e.message }); } }));
    ws.close(); break;
  }
} catch (e) { out.error = String(e.stack || e); } finally {
  fs.writeFileSync(OUT + '/result.json', JSON.stringify(out, null, 1)); fs.writeFileSync(OUT + '/console.log', log.join('\n')); console.log(JSON.stringify(out, null, 1));
  await ctx?.close().catch(() => {}); srv.kill(); fs.rmSync(prof, { recursive: true, force: true });
}
