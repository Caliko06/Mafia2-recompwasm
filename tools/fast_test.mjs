#!/usr/bin/env node
// Fast-fail / fast-forward Desktop Chrome WebGPU test runner for Mafia II WASM.
//
// Examples:
//   node tools/fast_test.mjs --build <builds>/<name>_split --chapter bench --ffwd --stop-on "nvidia_bench\\.sds"
//   node tools/fast_test.mjs --build <builds>/<name>_split --chapter bench --ffwd --stop-on "SetStreamSourceFreq"
//   node tools/fast_test.mjs --url "http://127.0.0.1:5180/" --chapter 2 --stop-on "First Present"
//   node tools/fast_test.mjs --build <builds>/<name>_split --chapter bench --stop-on "RuntimeError"
//
// Features:
//   - Automatically passes RN_MOVIE_SKIP=1 (disable with --no-movie-skip) and optional ?ffwd=1 (--ffwd[=until[,rate]]).
//   - Millisecond-exact --stop-on <regex> and --fail-on <regex> (event-driven, zero polling lag).
//   - Supports --chapter <spec> (bench, 1, 2, 7, 15, ...) with event-driven menu auto-Enter once MenuBackground opens.
//   - Auto-starts & cleans up tools/serve_demo.py when --build is passed without --url.
//   - Prints a single structured timing line:
//       FAST_TEST status=... wasm_ready_ms=... first_present_ms=... target_ms=... avg_fps=... errors=...
import { createRequire } from 'node:module';
import { existsSync, mkdirSync, rmSync, cpSync, writeFileSync, appendFileSync, readFileSync } from 'node:fs';
import { spawn, execFileSync } from 'node:child_process';
import { createServer } from 'node:net';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { requireTarget, webDirFor, provenance, assertServedIsBuild, provLine } from './lib/provenance.mjs';
import { M2, loadPlaywright, chromeOpts, onSignalCleanup } from './m2env.mjs';   // this machine's folders and browser (tools/m2env.py)

const __dirname = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(__dirname, '..');

function usage(code = 0) {
  console.log(`Usage: node tools/fast_test.mjs [options]
  --url <http://...>        Connect to an already-running serve_demo.py URL
  --build <dir>             Auto-serve this build dir (required unless --url; with --url: checked == served wasm)
  --web-dir <dir>           Web dir to serve (default: the build's frozen web/, else <repo>/web)
  --game-dir <dir>          GOG game directory (auto-detected if omitted)
  --physx-dir <dir>         PhysX System Software directory (auto-detected if omitted)
  --movies-dir <dir>        .bkm movies directory (auto-detected if omitted)
  --save-seed <dir>         Seed fresh save folder from this checkpoint directory
  --out <dir>               Output directory for console.log, marks.json, result.json, screenshots
  --chapter <spec>          Arm RN_CHAPTER=<spec> (bench, 1, 2, 7, 15, summer, finale, ...)
  --movie-skip[=<val>]      Pass RN_MOVIE_SKIP=<val> (default: ON with value "1")
  --no-movie-skip           Do not pass RN_MOVIE_SKIP
  --ffwd[=<until[,rate]>]   Pass ?ffwd=1 (or ?ffwd=<until[,rate]>) through logos/menus/loading
  --no-ffwd                 Disable ?ffwd (default)
  --stop-on <regex>         Exit 0 immediately when console matches regex (repeatable)
  --fail-on <regex>         Exit 1 immediately when console matches regex (repeatable)
  --no-default-fail         Disable default STOP/RuntimeError/pageerror/crash fail-on patterns
  --timeout <secs>          Max wall seconds before timeout exit (default: 90)
  --env <K=V,K=V>           Extra ?env= entries
  --args <str>              Game command line switches (?args=...)
  --keys <spec>             Timed keys like RN_WEB_KEYS ("25:Enter,28:Enter" or "g20:Enter")
  --auto-enter              Auto-press Enter after menu opens until chapter PostRequest (default with --chapter)
  --no-auto-enter           Disable menu auto-Enter
  --filelog / --no-filelog  Pass RN_FILELOG=1 (default: ON)
  --shot                    Take a PNG screenshot right when --stop-on / end triggers
  --shot-every <secs>       After First Present, save a full-size PNG every <secs> (shots.log: wall ms, presents, guest ms)
  --own-copy <dir>          Server without a game folder: pick <dir> on the title card as a player would (web/byo.js)
  --own-extra <f,f>         ...then add these files (PhysXCore.dll, NxCooking.dll)
  --init-script <file.js>   Script injected before the page's own (repeatable; tools/render/webgpu_*.js)
  --dump-at <secs:file.js>  At <secs> evaluate the expression ({json, images:{name: png base64}, shots:[{name, expr}]}:
                            each expr is evaluated and then screenshotted) into --out, then stop
  --probe <file.js>         Page expression evaluated with every --shot-every sample; its JSON result goes to shots.log
  --browser <name>          chromium (default) or webkit
  --phone                   Emulate a phone: iPhone/Android user agent, touch, isMobile, 844x390 landscape viewport
  --headed                  Show browser window (default: headless)
  --verbose                 Stream matching landmarks to stderr while running
  --json                    Print JSON instead of key=value summary line`);
  process.exit(code);
}

function parseArgs(argv) {
  const opts = {
    url: null,
    build: null,
    webDir: null,
    gameDir: null,
    physxDir: null,
    moviesDir: null,
    saveSeed: null,
    out: null,
    chapter: null,
    movieSkip: '1',
    ffwd: null,
    stopOn: [],
    failOn: [],
    defaultFail: true,
    timeout: 90,
    env: '',
    args: '',
    query: '',
    browser: 'chromium',
    profile: '',
    port: 0,
    keys: process.env.RN_WEB_KEYS || '',
    autoEnter: null,
    filelog: true,
    shot: false,
    shotEvery: 0,
    probe: null,
    initScripts: [],
    dumpAt: null,
    headless: true,
    verbose: false,
    json: false,
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    const next = () => {
      if (i + 1 >= argv.length) throw new Error(`missing value for ${a}`);
      return argv[++i];
    };
    if (a === '-h' || a === '--help') usage(0);
    else if (a === '--url') opts.url = next();
    else if (a === '--build') opts.build = next();
    else if (a === '--web-dir') opts.webDir = next();
    else if (a === '--game-dir') opts.gameDir = next();
    else if (a === '--physx-dir') opts.physxDir = next();
    else if (a === '--movies-dir') opts.moviesDir = next();
    else if (a === '--save-seed') opts.saveSeed = next();
    else if (a === '--out') opts.out = next();
    else if (a === '--chapter') opts.chapter = next();
    else if (a === '--movie-skip') opts.movieSkip = (argv[i + 1] && !argv[i + 1].startsWith('-')) ? next() : '1';
    else if (a.startsWith('--movie-skip=')) opts.movieSkip = a.slice('--movie-skip='.length) || '1';
    else if (a === '--no-movie-skip') opts.movieSkip = null;
    else if (a === '--ffwd') opts.ffwd = (argv[i + 1] && !argv[i + 1].startsWith('-')) ? next() : '1';
    else if (a.startsWith('--ffwd=')) opts.ffwd = a.slice('--ffwd='.length) || '1';
    else if (a === '--no-ffwd') opts.ffwd = null;
    else if (a === '--stop-on') opts.stopOn.push(new RegExp(next()));
    else if (a.startsWith('--stop-on=')) opts.stopOn.push(new RegExp(a.slice('--stop-on='.length)));
    else if (a === '--fail-on') opts.failOn.push(new RegExp(next()));
    else if (a.startsWith('--fail-on=')) opts.failOn.push(new RegExp(a.slice('--fail-on='.length)));
    else if (a === '--no-default-fail') opts.defaultFail = false;
    else if (a === '--timeout') opts.timeout = Number(next());
    else if (a === '--env') opts.env = opts.env ? `${opts.env},${next()}` : next();
    else if (a === '--args') opts.args = next();
    else if (a === '--query') opts.query = opts.query ? `${opts.query}&${next()}` : next();
    else if (a === '--keys') opts.keys = next();
    else if (a === '--auto-enter') opts.autoEnter = true;
    else if (a === '--no-auto-enter') opts.autoEnter = false;
    else if (a === '--filelog') opts.filelog = true;
    else if (a === '--no-filelog') opts.filelog = false;
    else if (a === '--shot') opts.shot = true;
    else if (a === '--own-copy') opts.ownCopy = next();
    else if (a === '--own-extra') opts.ownExtra = next().split(',');
    else if (a === '--shot-every') opts.shotEvery = Number(next());
    else if (a === '--init-script') opts.initScripts.push(next());
    else if (a === '--dump-at') {
      const v = next(), i = v.indexOf(':');
      opts.dumpAt = { secs: Number(v.slice(0, i)), expr: readFileSync(v.slice(i + 1), 'utf8') };
    }
    else if (a === '--probe') opts.probe = readFileSync(next(), 'utf8');
    // --profile <dir>: persistent Chrome profile (IndexedDB pipeline cache + Dawn disk cache survive between runs = a real
    // second visit). IndexedDB is per origin, so a profile run serves on a fixed port (--port, default 61377).
    else if (a === '--browser') opts.browser = next();
    else if (a === '--profile') opts.profile = resolve(next());
    else if (a === '--port') opts.port = Number(next());
    else if (a === '--phone') opts.phone = true;
    else if (a === '--headed') opts.headless = false;
    else if (a === '--headless') opts.headless = true;
    else if (a === '--verbose' || a === '-v') opts.verbose = true;
    else if (a === '--json') opts.json = true;
    else throw new Error(`unknown argument: ${a}`);
  }
  if (opts.autoEnter === null) {
    opts.autoEnter = Boolean(opts.chapter) && !opts.keys;
  }
  requireTarget(opts, 'fast_test');
  if (opts.build && !opts.url) opts.webDir ||= webDirFor(opts.build, ROOT);
  return opts;
}

function firstExisting(candidates) {
  for (const c of candidates) {
    if (c && existsSync(c)) return c;
  }
  return null;
}

function pickFreePort() {
  return new Promise((res, rej) => {
    const s = createServer();
    s.unref();
    s.on('error', rej);
    s.listen(0, '127.0.0.1', () => {
      const { port } = s.address();
      s.close(() => res(port));
    });
  });
}

async function waitHealthz(port, timeoutMs = 15000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    try {
      const r = await fetch(`http://127.0.0.1:${port}/healthz`);
      if (r.ok) return;
    } catch {}
    await new Promise(r => setTimeout(r, 40));
  }
  throw new Error(`serve_demo.py did not become ready on port ${port} within ${timeoutMs} ms`);
}

function buildTargetUrl(baseUrl, opts) {
  const u = new URL(baseUrl);
  const envParts = [];
  const existingEnv = u.searchParams.get('env');
  if (existingEnv) envParts.push(existingEnv);
  if (opts.filelog && !/\bRN_FILELOG=/.test(existingEnv || '') && !/\bRN_FILELOG=/.test(opts.env)) {
    envParts.push('RN_FILELOG=1');
  }
  if (opts.movieSkip && !/\bRN_MOVIE_SKIP=/.test(existingEnv || '') && !/\bRN_MOVIE_SKIP=/.test(opts.env)) {
    envParts.push(`RN_MOVIE_SKIP=${opts.movieSkip}`);
  }
  if (opts.chapter && !/\bRN_CHAPTER=/.test(existingEnv || '') && !/\bRN_CHAPTER=/.test(opts.env)) {
    envParts.push(`RN_CHAPTER=${opts.chapter}`);
  }
  if (opts.env) envParts.push(opts.env);
  if (envParts.length) u.searchParams.set('env', envParts.join(','));
  if (opts.ffwd && !u.searchParams.has('ffwd')) u.searchParams.set('ffwd', opts.ffwd);
  if (opts.args && !u.searchParams.has('args')) u.searchParams.set('args', opts.args);
  if (opts.query) {
    for (const [k, v] of new URLSearchParams(opts.query)) u.searchParams.set(k, v);
  }
  return u.toString();
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const { chromium, webkit } = loadPlaywright();
  if (!['chromium', 'webkit'].includes(opts.browser)) throw new Error(`unknown --browser ${opts.browser}`);
  const engine = opts.browser === 'webkit' ? webkit : chromium;

  const outDir = opts.out || (M2.M2_TMP
    ? `${M2.M2_TMP}/fast_test_${Date.now()}_${process.pid}`
    : resolve(ROOT, `build/fast_test_${Date.now()}`));
  mkdirSync(outDir, { recursive: true });

  let serverProc = null;
  let baseUrl = opts.url;

  if (!baseUrl) {
    const port = opts.port || (opts.profile ? 61377 : await pickFreePort());
    const gameDir = opts.gameDir || firstExisting([M2.M2_GAME]);
    if (!gameDir) throw new Error(`no game folder at ${M2.M2_GAME}: pass --game-dir <dir> or run tools/setup.sh`);
    const physxDir = opts.physxDir || firstExisting([resolve(opts.build, 'physx'), M2.M2_PHYSX]);
    const moviesDir = opts.moviesDir || firstExisting([process.env.RN_MOVIES_DIR, M2.M2_MOVIES]);
    if (!moviesDir) console.log(`fast_test: no movies folder (${M2.M2_MOVIES}): serving without movies`);
    const saveDir = resolve(outDir, 'save');
    rmSync(saveDir, { recursive: true, force: true });
    mkdirSync(saveDir, { recursive: true });
    if (opts.saveSeed) cpSync(opts.saveSeed, saveDir, { recursive: true });

    const srvArgs = [
      resolve(ROOT, 'tools/serve_demo.py'),
      '--dir', gameDir,
      '--build', resolve(opts.build),
      '--web-dir', resolve(opts.webDir),
      '--save-dir', saveDir,
      '--port', String(port),
      '--parent-pid', String(process.pid),
    ];
    if (physxDir) srvArgs.push('--physx-dir', physxDir);
    if (moviesDir) srvArgs.push('--movies-dir', moviesDir);

    const srvLog = resolve(outDir, 'server.log');
    writeFileSync(srvLog, '');
    serverProc = spawn('python3', srvArgs, { stdio: ['ignore', 'pipe', 'pipe'] });
    serverProc.stdout.on('data', d => appendFileSync(srvLog, d));
    serverProc.stderr.on('data', d => appendFileSync(srvLog, d));
    await waitHealthz(port);
    baseUrl = `http://127.0.0.1:${port}/`;
  }

  const targetUrl = buildTargetUrl(baseUrl, opts);
  const defaultFailRe = /^(RELOAD |STOP |Stopped •|pageerror)|RuntimeError|WebAssembly\.RuntimeError|WASM abort/i;
  const failRegexes = opts.defaultFail ? [defaultFailRe, ...opts.failOn] : [...opts.failOn];

  const stopServer = () => { try { serverProc?.kill('SIGTERM'); } catch {} };
  process.on('exit', stopServer);
  onSignalCleanup(stopServer);
  const prov = await provenance({ build: opts.build, baseUrl, targetUrl, webDir: opts.url ? null : opts.webDir, root: ROOT });
  assertServedIsBuild(prov);
  writeFileSync(resolve(outDir, 'provenance.json'), JSON.stringify(prov, null, 2) + '\n');

  const launchOpts = engine === webkit ? { headless: opts.headless } : chromeOpts({
    headless: opts.headless,
    args: [
      '--enable-unsafe-webgpu',
      '--ignore-gpu-blocklist',
      '--use-angle=metal',
      '--mute-audio',
      '--autoplay-policy=no-user-gesture-required',
      '--disable-background-timer-throttling',
      '--disable-renderer-backgrounding',
      // https: is tools/share.sh's self-signed certificate; this is the player's "Proceed" click.
      ...(targetUrl.startsWith('https:') ? ['--ignore-certificate-errors'] : []),
    ],
  });

  const viewport = { width: 1280, height: 900 };
  const pageOpts = { viewport, ignoreHTTPSErrors: targetUrl.startsWith('https:') };
  if (opts.phone) Object.assign(pageOpts, { viewport: { width: 844, height: 390 }, hasTouch: true, isMobile: true, deviceScaleFactor: 3,
    userAgent: engine === webkit ? 'Mozilla/5.0 (iPhone; CPU iPhone OS 26_0 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Mobile/15E148 Safari/604.1'
      : 'Mozilla/5.0 (Linux; Android 15; Pixel 9) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/158.0.0.0 Mobile Safari/537.36' });
  const browser = opts.profile
    ? await engine.launchPersistentContext(opts.profile, { ...launchOpts, ...pageOpts })
    : await engine.launch(launchOpts);
  const lines = [];
  const marks = {};
  let wasmReadyMs = null;
  let firstPresentMs = null;
  let targetMs = null;
  let menuReady = false;
  let chapterPosted = false;
  let errors = 0;
  let loads = 0;
  let status = 'timeout';
  let matchedLine = '';
  let resolved = false;
  let resolveDone;
  const donePromise = new Promise(r => { resolveDone = r; });

  const t0 = Date.now();
  const ms = () => Date.now() - t0;

  function finish(st, why, line = '') {
    if (resolved) return;
    resolved = true;
    status = st;
    matchedLine = line || why;
    if (st === 'ok') targetMs = ms();
    resolveDone({ status: st, why, line: matchedLine });
  }

  let autoTimer = null;
  let keyTimer = null;
  let shotTimer = null;
  let timeoutHandle = null;
  let finalPresents = 0;
  let finalGuestMs = null;

  try {
    const page = opts.profile ? await browser.newPage() : await browser.newPage(pageOpts);

    const inspectLine = (text, isError = false) => {
      const now = ms();
      if (lines.length < 200000) lines.push(`${now} ${text}`);

      if (text.startsWith('WASM ready') && wasmReadyMs === null) {
        wasmReadyMs = now;
        marks['WASM ready'] = now;
        if (opts.verbose) console.error(now, text.slice(0, 180));
      }
      if (text.startsWith('First Present') && firstPresentMs === null) {
        firstPresentMs = now;
        marks['First Present'] = now;
        if (opts.verbose) console.error(now, text.slice(0, 180));
      }
      for (const k of ['Calling main', 'images mapped', 'mafia2.exe entry', 'CreateDevice', 'ffwd: hand-off', 'MenuBackground.bik', 'chapter: PostRequest New Game', 'nvidia_bench.sds']) {
        if (text.includes(k) && !(k in marks)) {
          marks[k] = now;
          if (opts.verbose) console.error(now, text.slice(0, 180));
        }
      }
      if (text.includes('MenuBackground.bik')) menuReady = true;
      if (text.includes('chapter: PostRequest New Game')) chapterPosted = true;

      if (isError || /^(STOP |Stopped •|pageerror)|RuntimeError|WASM abort/.test(text)) {
        errors++;
      }

      // Check --stop-on BEFORE --fail-on so crash-bisect (--stop-on RuntimeError / STOP) exits 0.
      for (const re of opts.stopOn) {
        if (re.test(text)) {
          finish('ok', `stop-on:${re}`, text.slice(0, 240));
          return;
        }
      }
      for (const re of failRegexes) {
        if (re.test(text)) {
          finish('fail', `fail-on:${re}`, text.slice(0, 240));
          return;
        }
      }
    };

    page.on('console', m => inspectLine(m.text(), m.type() === 'error'));
    // A second document load is the browser reloading the page on its own (WebKit kills and reloads a heavy tab without
    // a 'crash' event): never a pass. Menu state restarts so --no-default-fail runs can follow the new instance.
    page.on('domcontentloaded', () => {
      if (++loads === 1) return;
      marks[`reload ${loads - 1}`] = ms();
      menuReady = chapterPosted = false;
      firstPresentMs = null;
      inspectLine(`RELOAD ${loads - 1}: the browser reloaded the page`, true);
    });
    page.on('pageerror', e => inspectLine(`pageerror ${e?.message || String(e)}`, true));
    page.on('crash', () => {
      errors++;
      finish('fail', 'crash', 'page crash');
    });

    // WebKit has no --mute-audio: route the page's audio through a zero gain (launched games stay silent).
    if (opts.browser === 'webkit') await page.addInitScript(() => {
      const d = Object.getOwnPropertyDescriptor(BaseAudioContext.prototype, 'destination');
      const silent = new WeakMap();
      Object.defineProperty(BaseAudioContext.prototype, 'destination', { get() {
        if (!silent.has(this)) {
          const g = this.createGain();
          g.gain.value = 0;
          g.connect(d.get.call(this));
          silent.set(this, g);
        }
        return silent.get(this);
      } });
    });
    for (const f of opts.initScripts) await page.addInitScript({ path: resolve(f) });
    await page.goto(targetUrl, { waitUntil: 'domcontentloaded' });
    if (opts.ownCopy) {
      await page.setInputFiles('#byo [data-in=folder]', opts.ownCopy, { timeout: 60000 });
      if (opts.ownExtra) await page.setInputFiles('#byo [data-in=extra]', opts.ownExtra);
    }

    // Optional timed key script (RN_WEB_KEYS compatible).
    const keys = (opts.keys || '').split(',').filter(Boolean).map(k => {
      const [t, code] = k.split(':');
      const on = /^[gp]/.test(t) ? t[0] : 'w';
      return { on, at: on === 'p' ? +t.slice(1) : 1000 * +(on === 'g' ? t.slice(1) : t), code };
    });

    const readClock = () => page.evaluate(() => {
      const M = window.rnModule;
      if (!M || !M._rn_telem_addr) return null;
      const a = M._rn_telem_addr() >>> 0;
      const presents = new Uint32Array(M.HEAPU8.buffer, a + 80, 1)[0] >>> 0;
      const guest = M._rn_guest_ms ? M._rn_guest_ms() : null;
      return { g: guest, p: presents };
    }).catch(() => null);

    if (keys.length) {
      let busy = false;
      keyTimer = setInterval(async () => {
        if (resolved || busy || !keys.length) return;
        busy = true;
        try {
          let due = false;
          if (keys[0].on === 'w') due = ms() >= keys[0].at;
          else {
            const c = await readClock();
            due = Boolean(c) && (keys[0].on === 'p' ? c.p >= keys[0].at : c.g !== null && c.g >= keys[0].at);
          }
          if (due && !resolved) {
            const { code } = keys.shift();
            await page.focus('canvas').catch(() => {});
            await page.keyboard.press(code, { delay: 80 }).catch(() => {});
            if (opts.verbose) console.error(ms(), 'key', code);
          }
        } finally {
          busy = false;
        }
      }, 80);
    }

    // Event-driven menu navigation when --chapter is armed: press Enter once MenuBackground opens
    // until chapter: PostRequest New Game fires (no fixed 25s/28s/31s blind sleeps).
    if (opts.autoEnter) {
      const intervalMs = opts.ffwd ? 220 : 420;
      let enterBusy = false;
      let enterCount = 0;
      autoTimer = setInterval(async () => {
        if (resolved || enterBusy || chapterPosted) return;
        const fallbackReady = firstPresentMs !== null && ms() - firstPresentMs > (opts.ffwd ? 3000 : 7000);
        if (!menuReady && !fallbackReady) return;
        enterBusy = true;
        try {
          await page.focus('canvas').catch(() => {});
          await page.keyboard.press('Enter', { delay: 60 }).catch(() => {});
          enterCount++;
          if (opts.verbose) console.error(ms(), `auto-enter #${enterCount}`);
        } finally {
          enterBusy = false;
        }
      }, intervalMs);
    }

    if (opts.shotEvery > 0) {
      let shotBusy = false;
      let lastShot = 0;
      shotTimer = setInterval(async () => {
        if (resolved || shotBusy || firstPresentMs === null || ms() - lastShot < opts.shotEvery * 1000) return;
        shotBusy = true;
        lastShot = ms();
        try {
          const c = await readClock();
          const probe = opts.probe ? ` probe=${JSON.stringify(await page.evaluate(opts.probe).catch(e => e.message.split('\n')[0]))}` : '';
          const name = `t${String(Math.round(lastShot / 1000)).padStart(3, '0')}s.png`;
          await page.screenshot({ path: resolve(outDir, name), timeout: 10000 });
          appendFileSync(resolve(outDir, 'shots.log'), `${name} wall_ms=${lastShot} presents=${c?.p ?? -1} guest_ms=${Math.round(c?.g ?? -1)}${probe}\n`);
        } catch (e) {
          appendFileSync(resolve(outDir, 'shots.log'), `screenshot failed wall_ms=${lastShot}: ${e.message.split('\n')[0]}\n`);
        } finally {
          shotBusy = false;
        }
      }, 250);
    }

    if (opts.dumpAt) {
      setTimeout(async () => {
        try {
          await page.screenshot({ path: resolve(outDir, 'dump-before.png') });
          const d = await page.evaluate(opts.dumpAt.expr);
          await page.screenshot({ path: resolve(outDir, 'dump-after.png') });
          writeFileSync(resolve(outDir, 'dump.json'), JSON.stringify(d.json, null, 1));
          for (const [name, b64] of Object.entries(d.images || {})) writeFileSync(resolve(outDir, name), Buffer.from(b64, 'base64'));
          for (const shot of d.shots || []) {
            await page.evaluate(shot.expr);
            await page.screenshot({ path: resolve(outDir, shot.name) });
          }
          finish('ok', 'dumped');
        } catch (e) {
          finish('fail', 'dump', `dump failed: ${e.message.split('\n')[0]}`);
        }
      }, opts.dumpAt.secs * 1000);
    }

    timeoutHandle = setTimeout(() => {
      finish(opts.stopOn.length ? 'timeout' : 'ok', 'timeout', '');
    }, Math.max(100, opts.timeout * 1000));

    await donePromise;

    clearTimeout(timeoutHandle);
    if (autoTimer) clearInterval(autoTimer);
    if (keyTimer) clearInterval(keyTimer);
    if (shotTimer) clearInterval(shotTimer);

    // Grab final telemetry snapshot immediately on exit.
    const finalClock = await readClock();
    if (finalClock) {
      finalPresents = finalClock.p;
      finalGuestMs = finalClock.g;
    }

    if (opts.shot) {
      const shotPath = resolve(outDir, `shot-${status}.png`);
      try {
        await page.screenshot({ path: shotPath, timeout: 3000 });
        try { execFileSync('sips', ['-Z', '1000', shotPath], { stdio: 'ignore' }); } catch {}
      } catch {}
    }
  } finally {
    if (timeoutHandle) clearTimeout(timeoutHandle);
    if (autoTimer) clearInterval(autoTimer);
    if (keyTimer) clearInterval(keyTimer);
    if (shotTimer) clearInterval(shotTimer);
    await browser.close().catch(() => {});
    if (serverProc) {
      try { serverProc.kill('SIGTERM'); } catch {}
    }
  }

  const wallMs = ms();
  const activeSec = firstPresentMs !== null ? Math.max(0.001, (wallMs - firstPresentMs) / 1000) : 0;
  const avgFps = (firstPresentMs !== null && finalPresents > 0) ? Number((finalPresents / activeSec).toFixed(2)) : 0;

  const result = {
    status,
    url: targetUrl,
    out_dir: outDir,
    wasm_ready_ms: wasmReadyMs,
    first_present_ms: firstPresentMs,
    target_ms: targetMs,
    wall_ms: wallMs,
    avg_fps: avgFps,
    presents: finalPresents,
    guest_ms: finalGuestMs !== null ? Number(finalGuestMs.toFixed(1)) : null,
    errors,
    reloads: Math.max(0, loads - 1),
    match: matchedLine,
    marks,
    provenance: prov,
  };

  writeFileSync(resolve(outDir, 'console.log'), lines.join('\n') + '\n');
  writeFileSync(resolve(outDir, 'marks.json'), JSON.stringify({ ...marks, status, wall_ms: wallMs }, null, 2) + '\n');
  writeFileSync(resolve(outDir, 'result.json'), JSON.stringify(result, null, 2) + '\n');

  if (opts.json) {
    console.log(JSON.stringify(result));
  } else {
    const cleanMatch = matchedLine.replace(/\s+/g, ' ').replace(/"/g, "'").slice(0, 140);
    console.log(
      `FAST_TEST status=${status} wasm_ready_ms=${wasmReadyMs ?? -1} first_present_ms=${firstPresentMs ?? -1} ` +
      `target_ms=${targetMs ?? -1} avg_fps=${avgFps.toFixed(2)} errors=${errors} reloads=${result.reloads} ` +
      `wall_ms=${wallMs} presents=${finalPresents} ${provLine(prov)} match="${cleanMatch}"`
    );
  }

  process.exit(status === 'ok' ? 0 : 1);
}

main().catch(err => {
  console.error('FAST_TEST ERROR:', err?.stack || String(err));
  process.exit(2);
});
