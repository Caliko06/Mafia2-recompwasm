// The M2_* variables for the node tools (tools/m2env.py: environment, then tools/local.env, then defaults), the
// Playwright module wherever npm put it, and the browser and server arguments every test shares.
import { execFileSync } from 'node:child_process';
import { createRequire } from 'node:module';
import { existsSync, mkdirSync } from 'node:fs';
import { homedir } from 'node:os';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
export const M2 = JSON.parse(execFileSync('python3', [resolve(here, 'm2env.py'), '--json'], { encoding: 'utf8' }));
export const ROOT = M2.ROOT;
if (M2.M2_TMP && !process.env.TMPDIR) { mkdirSync(M2.M2_TMP, { recursive: true }); process.env.TMPDIR = M2.M2_TMP; }

const CLEANUPS = new Set();
let sigWired = false;
let sigShuttingDown = false;
const SIG_CODE = { SIGHUP: 129, SIGINT: 130, SIGTERM: 143 };

export function onSignalCleanup(fn) {
  CLEANUPS.add(fn);
  if (!sigWired) {
    sigWired = true;
    for (const sig of ['SIGINT', 'SIGTERM', 'SIGHUP']) {
      process.on(sig, () => {
        if (sigShuttingDown) return;
        sigShuttingDown = true;
        const code = SIG_CODE[sig] || 143;
        const t = setTimeout(() => process.exit(code), 3000);
        t.unref();
        Promise.allSettled([...CLEANUPS].map(f => Promise.resolve().then(f))).finally(() => process.exit(code));
      });
    }
  }
  return () => CLEANUPS.delete(fn);
}

const WRAPPED = Symbol('m2env.sigwrap');

function wrapPlaywright(pw) {
  if (!pw || pw[WRAPPED]) return pw;
  pw[WRAPPED] = true;
  for (const name of ['chromium', 'webkit', 'firefox']) {
    const bt = pw[name];
    if (!bt) continue;
    for (const method of ['launch', 'launchPersistentContext']) {
      if (typeof bt[method] !== 'function') continue;
      const orig = bt[method].bind(bt);
      bt[method] = async (...args) => {
        const handle = await orig(...args);
        const drop = onSignalCleanup(() => handle.close().catch(() => {}));
        if (typeof handle.once === 'function') {
          handle.once('disconnected', drop);
          handle.once('close', drop);
        }
        return handle;
      };
    }
  }
  return pw;
}

export function loadPlaywright() {
  const roots = [ROOT, process.cwd(), homedir(), '/opt/homebrew/lib', '/usr/local/lib'];
  try { roots.push(resolve(execFileSync('npm', ['root', '-g'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] }).trim(), '..')); } catch {}
  for (const r of roots) { try { return wrapPlaywright(createRequire(r + '/node_modules/')('playwright')); } catch {} }
  throw new Error('playwright not found: run `npm install playwright` in the repository (tools/setup.sh checks it)');
}

// Browser binary: M2_CHROME (CHROME_BIN still works), else a chrome-bot wrapper on PATH (m2env.py), else the Chromium
// Playwright installed. Tests are headless and muted either way.
export function chromeOpts(opts = {}) {
  const bin = process.env.CHROME_BIN || M2.M2_CHROME;
  return bin && existsSync(bin) ? { ...opts, executablePath: bin } : opts;
}

// tools/serve_demo.py arguments for this machine. Optional inputs are passed only when they are there, and the boot
// pack only when tools/boot_pack.py says it matches the game folder (it rebuilds a missing or stale one).
export function serveArgs({ build, port, saveDir, webDir, pack = true, game, physx, movies, parentPid = process.pid }) {
  const a = [resolve(ROOT, 'tools/serve_demo.py'), '--port', String(port), '--build', resolve(build),
             '--web-dir', resolve(webDir || build + '/web'), '--save-dir', saveDir, '--dir', game || M2.M2_GAME];
  if (parentPid) a.push('--parent-pid', String(parentPid));
  const px = physx || M2.M2_PHYSX, mv = movies || M2.M2_MOVIES;
  if (px && existsSync(px)) a.push('--physx-dir', px);
  if (mv && existsSync(mv)) a.push('--movies-dir', mv);
  if (pack) {
    let p = '';
    try { p = execFileSync('python3', [resolve(ROOT, 'tools/boot_pack.py'), '--ensure'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'inherit'] }).trim(); } catch {}
    if (p) a.push('--pack', p);
  }
  return a;
}
