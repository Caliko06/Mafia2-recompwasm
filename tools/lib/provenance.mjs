// What a run really ran, stamped into every result so no verdict can be drawn from the wrong build.
// 2026-12-14: a 52-min PhysX lane measured the harness's silent default build (v15_beast_split) and reported it as
// the x87-fix build; an "APEX High" A/B ran the default profile in both arms. Field names follow wasm-kit
// gates/trust.mjs (buildSha, artifactSha256), so `re-rsi ab` and trust.mjs read these results directly.
import { createHash } from 'node:crypto';
import { createReadStream, existsSync, readFileSync } from 'node:fs';
import { execFileSync } from 'node:child_process';
import { basename, resolve } from 'node:path';

const WASM = ['wasm/mafia2.wasm', 'out/mafia2.wasm', 'mafia2.wasm'];

export function requireTarget(opts, tool) {
  if (opts.url || opts.build) return;
  throw new Error(`${tool}: pass --build <dir> (or --url of a running server). There is no default build: ` +
    'a silent default once cost a 52-min lane whose result was the wrong build.');
}

// A ship.sh build freezes its own web/ next to the wasm; pairing a build with a newer checkout web/ is a mismatch.
export function webDirFor(build, root) {
  const frozen = build && resolve(build, 'web');
  return frozen && existsSync(resolve(frozen, 'boot.js')) ? frozen : resolve(root, 'web');
}

function sha256File(p) {
  return new Promise((ok, fail) => {
    const h = createHash('sha256');
    createReadStream(p).on('data', d => h.update(d)).on('end', () => ok(h.digest('hex'))).on('error', fail);
  });
}

async function sha256Url(u) {
  const r = await fetch(u);
  if (!r.ok) return null;
  const h = createHash('sha256');
  for await (const c of r.body) h.update(c);
  return h.digest('hex');
}

export async function provenance({ build, baseUrl, targetUrl, webDir, root }) {
  const p = { build: build ? resolve(build) : null, buildSha: null, artifactSha256: null, servedSha256: null,
              webDir: webDir || null, query: null, harness: null };
  if (build) {
    const c = resolve(build, 'COMMIT');
    if (existsSync(c)) p.buildSha = readFileSync(c, 'utf8').trim();
    const w = WASM.map(r => resolve(build, r)).find(f => existsSync(f));
    if (w) p.artifactSha256 = await sha256File(w);
  }
  if (baseUrl) p.servedSha256 = await sha256Url(new URL('out/mafia2.wasm', baseUrl)).catch(() => null);
  if (targetUrl) { const u = new URL(targetUrl); p.query = u.pathname + u.search; }
  try { p.harness = execFileSync('git', ['-C', root, 'describe', '--always', '--dirty'], { encoding: 'utf8' }).trim(); } catch {}
  return p;
}

// Served bytes must be the build you named; otherwise the run measures some other server's wasm.
export function assertServedIsBuild(p) {
  if (p.artifactSha256 && p.servedSha256 && p.artifactSha256 !== p.servedSha256)
    throw new Error(`served wasm ${p.servedSha256.slice(0, 12)} != --build ${basename(p.build)} ` +
      `${p.artifactSha256.slice(0, 12)}: the server is not serving the build you named`);
}

export function provLine(p) {
  const id = (p.artifactSha256 || p.servedSha256 || '?').slice(0, 12);
  return `build=${p.build ? basename(p.build) : 'url'}@${p.buildSha || '?'} wasm=${id} web=${p.webDir ? basename(resolve(p.webDir, '..')) + '/web' : '?'}`;
}
