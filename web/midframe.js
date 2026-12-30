'use strict';
// Pictures between two steps of the game. The game of 2010 computes one step for every picture; here a step is computed once and web/gpu.js
// draws its command list twice: first with the shader constants halfway between this step and the one before, then as the game sent it.
// Pure arithmetic on the packets of host/gpu.h (no GPU, no DOM): tools/mid/offline.mjs scores the same code against real middle pictures.
//
// What the vertex constants mean, read in the game's own shaders (36 of 123 index bones; tools/mid/shader.mjs): c0-c3 camera, c9 its position,
// c49-c51 the object's 3x4 world matrix, c60 + 3 b the matrix of bone b, c56 unpacks positions. Blocks arrive packed (only the registers the
// shader reads, in order: host/d3d9.c, web/gpu.js compactUniforms), bones as the whole window.
//  1. A draw is found in the previous step by what it draws (pipeline, textures, buffers, range, target); among equal ones, by where it stands.
//  2. A draw with no partner stands still: registers it shares with a paired neighbour of the same pipeline (camera, sun, shadow matrices)
//     take the neighbour's previous values, the rest are its own.
//  3. Matrices that turn far in one step (wheels: 75 degrees at 13 m/s) turn halfway; the mean of two matrices would shrink them.
(root => {
const CLEAR = 2, PRESENT = 3, DRAW = 4, READ = 11, BLIT = 16, X_PIPE = 0, X_BINDS = 1, X_UV = 2, X_UP = 3, X_RT = 5, X_RTL = 6, X_DS = 7, X_VP = 9,
  X_COUNT = 21, X_FIRST = 22, X_BASEV = 23, X_NINST = 24, X_IB = 25, X_IFMT = 26, X_IOFF = 27, X_SMASK = 28, X_STREAM = 29;
const WORLD = 49, BONES = 60, JUMP = 6;                                   // metres in one step that are not motion (650 km/h)
const popc = x => { let n = 0; for (; x; x &= x - 1) n++; return n; };

// The registers a shader reads: n rows in its block, row[r] the row of register r (-1: not read). bones: the block is the whole window.
function constRows(code, isPs) {
  const re = isPs ? /\bup\.pc\[([^\]]+)\]/g : /\buc\.c\[([^\]]+)\]/g, row = new Int16Array(256).fill(-1); let m, rel = false;
  while ((m = re.exec(code))) if (/^\d+$/.test(m[1]) && +m[1] < 256) row[+m[1]] = 0; else { rel = true; break; }
  if (rel) { for (let r = 0; r < 256; r++) row[r] = r; return { n: isPs ? 224 : 256, row, world: -1, bones: isPs ? -1 : BONES }; }
  let n = 0; for (let r = 0; r < 256; r++) if (!row[r]) row[r] = n++;
  return { n, row, world: !isPs && row[WORLD] >= 0 && row[WORLD + 2] >= 0 ? row[WORLD] : -1, bones: -1 };
}
const NONE = { n: 0, row: null, world: -1, bones: -1 };

const step = () => ({ n: 0, key: new Float64Array(4096), pipe: new Int32Array(4096), uv: new Int32Array(4096), up: new Int32Array(4096), uni: new Float32Array(1 << 18), bytes: 0, ok: false });

class MidFrame {
  constructor(rows) {
    this.rows = rows;                                              // pipeline id -> { vs, ps } (constRows), or null: then the draw stays as it is
    this.at = new Int32Array(1 << 17); this.a0 = 0;                // the draw at command word a0 + i: at[i] is its number + 1
    this.A = step(); this.B = step(); this.ok = false; this.base = 0;
    this.out = new Float32Array(1 << 17); this.outN = 0;           // the halfway blocks, 256-byte aligned; they go behind the step's own (base)
    this.uv = new Int32Array(4096); this.up = new Int32Array(4096);
    this.groups = new Map(); this.blocks = new Map(); this.donor = new Map(); this.used = new Uint8Array(4096); this.link = new Int32Array(4096); this.pal = new Int32Array(4096);
    this.stats = { draws: 0, paired: 0, alone: 0, donated: 0, jumped: 0, blocks: 0 }; this.mat = new Float64Array(48);
  }
  reset() { this.A.ok = this.B.ok = this.ok = false; }

  // The next step: commands h[at..end), constants at byte `uni` (nuni bytes) of the heap. True when the halfway picture can be drawn.
  next(h, f, at, end, uni, nuni, mix = 0.5) {
    const S = this.A; this.A = this.B; this.B = S;
    S.n = 0; S.ok = false; this.ok = false;
    if (this.at.length < end - at) this.at = new Int32Array(2 * (end - at)); this.a0 = at; let shown = 0, other = 0;
    const words = nuni >>> 2;
    if (S.uni.length < words) S.uni = new Float32Array(words * 2);
    S.uni.set(f.subarray(uni >>> 2, (uni >>> 2) + words)); S.bytes = nuni;
    let n = 0;
    for (let i = at; i < end;) {
      const op = h[i] & 255, a = i + 1; i = a + (h[i] >>> 8);
      if (op === PRESENT) shown++; else if (op === READ || shown && (op === DRAW || op === CLEAR || op === BLIT)) other++;
      if (op !== DRAW) continue;
      this.at[a - at] = n + 1;
      if (n === S.key.length) this.grow();
      let x = 0x811c9dc5, y = 0x9e3779b1;
      const add = w => { x = Math.imul(x ^ w, 0x01000193); x ^= x >>> 15; y = Math.imul(y ^ w, 0x85ebca6b); y ^= y >>> 13; };
      add(h[a + X_PIPE]); add(h[a + X_BINDS]); add(h[a + X_RT]); add(h[a + X_RTL]); add(h[a + X_DS]); add(h[a + X_COUNT]); add(h[a + X_NINST]); add(h[a + X_IFMT]);
      add(h[a + X_VP + 2]); add(h[a + X_VP + 3]);
      const s = popc(h[a + X_SMASK]); let resident = 1;
      for (let k = 0; k < s; k++) { const id = h[a + X_STREAM + 2 * k]; add(id); if (id) add(h[a + X_STREAM + 2 * k + 1]); else resident = 0; }
      const ib = h[a + X_IB]; add(ib); if (ib) add(h[a + X_IOFF]);
      if (ib || resident) { add(h[a + X_FIRST]); add(h[a + X_BASEV]); }
      S.key[n] = (x >>> 0) * 1048576 + (y >>> 12); S.pipe[n] = h[a + X_PIPE]; S.uv[n] = h[a + X_UV] >>> 2; S.up[n] = h[a + X_UP] >>> 2; n++;
    }
    S.n = n; S.ok = n >= 100 && shown === 1 && !other;             // a step in play that is one packet: its last act is the Present, nothing is read back
    if (!S.ok || !this.A.ok) return false;
    this.pair(mix);
    return this.ok = true;
  }
  grow() {
    const twice = (o, k) => { const x = new o[k].constructor(2 * o[k].length); x.set(o[k]); o[k] = x; };
    for (const S of [this.A, this.B]) if (S.key.length === this.B.key.length) for (const k of ['key', 'pipe', 'uv', 'up']) if (S !== this.B) twice(S, k);
    for (const k of ['key', 'pipe', 'uv', 'up']) twice(this.B, k);
    for (const k of ['uv', 'up', 'used', 'link', 'pal']) twice(this, k);
  }

  // How far draw j of this step stands from draw i of the step before: 0 the same place; metres where the shader has a matrix.
  far(i, j, vs) {
    const a = this.A.uni, b = this.B.uni, p = this.A.uv[i], q = this.B.uv[j], w = vs.bones >= 0 ? BONES : vs.world; let s = 0;
    if (w >= 0) { for (let k = 4 * w, e = k + 12; k < e; k++) { const d = a[p + k] - b[q + k]; s += d < 0 ? -d : d; } return s === s ? s : 1e9; }
    for (let k = 0, e = 4 * vs.n; k < e; k++) { const d = a[p + k] - b[q + k]; s += d < 0 ? -d : d; }
    return s === s ? s : 1e9;
  }
  pair(mix) {
    const { A, B, groups, link, used, stats, donor } = this;
    groups.clear(); donor.clear(); this.blocks.clear(); used.fill(0, 0, A.n); this.outN = 0; this.base = (B.bytes + 255) & ~255;
    stats.draws = B.n; stats.paired = stats.alone = stats.donated = stats.jumped = stats.blocks = 0;
    for (let i = A.n - 1; i >= 0; i--) { const k = A.key[i], q = groups.get(k); link[i] = q === undefined ? -1 : q; groups.set(k, i); }   // drawing order
    const pal = this.pal;                                          // draw j's partner in the step before, or -1
    for (let j = 0; j < B.n; j++) {
      const info = this.rows(B.pipe[j]); let best = -1, d = Infinity;
      if (info) {
        for (let i = groups.get(B.key[j]) ?? -1, t = 0; i >= 0 && t < 64; i = link[i], t++) if (!used[i]) { const e = this.far(i, j, info.vs); if (e < d) { d = e; best = i; if (!e) break; } }
        if (best >= 0 && (info.vs.world >= 0 || info.vs.bones >= 0) && this.moved(best, j, info.vs) > JUMP) { best = -1; stats.jumped++; }
      }
      pal[j] = best; if (best >= 0) { used[best] = 1; stats.paired++; if (!donor.has(B.pipe[j])) donor.set(B.pipe[j], j); } else stats.alone++;
      if (this.trace) this.trace.push([best, j]);
    }
    for (let j = 0; j < B.n; j++) {
      const info = this.rows(B.pipe[j]), i = pal[j]; let k = j, from = i;
      if (info && i < 0) { k = donor.get(B.pipe[j]) ?? -1; from = k >= 0 ? pal[k] : -1; if (from >= 0) stats.donated++; }
      if (!info || from < 0) { this.uv[j] = 4 * B.uv[j]; this.up[j] = 4 * B.up[j]; continue; }
      this.uv[j] = this.block(A.uv[from], B.uv[k], B.uv[j], info.vs, mix);
      this.up[j] = this.block(A.up[from], B.up[k], B.up[j], info.ps, mix);
    }
  }
  moved(i, j, vs) {
    const a = this.A.uni, b = this.B.uni, w = 4 * (vs.bones >= 0 ? BONES : vs.world), p = this.A.uv[i] + w, q = this.B.uv[j] + w;
    return Math.abs(a[p + 3] - b[q + 3]) + Math.abs(a[p + 7] - b[q + 7]) + Math.abs(a[p + 11] - b[q + 11]);
  }
  // The byte offset of the block halfway to block q. p is the partner's block a step before; k is q itself for a paired draw, else the donor's
  // block now: then only the registers q shares with it move, by what the donor's did. q's own offset when nothing moves.
  block(p, k, q, s, mix) {
    const n = 4 * s.n; if (!n) return 4 * q;
    const id = ((p >>> 6) * 65536 + (q >>> 6)) * 65536 + (k === q ? 0 : (k >>> 6) + 1), got = this.blocks.get(id); if (got !== undefined) return got;
    const a = this.A.uni, b = this.B.uni; let r = 0, off = 4 * q;
    if (k === q) while (r < n && a[p + r] === b[q + r]) r++;
    else for (; r < n; r += 4) { let x = 1; for (let c = 0; c < 4; c++) if (b[k + r + c] !== b[q + r + c]) x = 0; if (x) { for (let c = 0; c < 4; c++) if (a[p + r + c] !== b[q + r + c]) x = 2; } if (x === 2) break; }
    if (r < n) {
      const m = (n + 63) & ~63, w = this.outN;
      if (w + m > this.out.length) { const x = new Float32Array(Math.max(this.out.length * 2, w + m)); x.set(this.out); this.out = x; }
      const o = this.out; this.outN += m; o.fill(0, w + n, w + m);
      for (r = 0; r < n; r += 4) {
        if (k !== q && !(b[k + r] === b[q + r] && b[k + r + 1] === b[q + r + 1] && b[k + r + 2] === b[q + r + 2] && b[k + r + 3] === b[q + r + 3])) { for (let c = 0; c < 4; c++) o[w + r + c] = b[q + r + c]; continue; }
        for (let c = 0; c < 4; c++) { const x = a[p + r + c], y = b[q + r + c], z = x + (y - x) * mix; o[w + r + c] = z - z === 0 ? z : y; }
      }
      if (k === q) { if (s.world >= 0) this.turn(a, p + 4 * s.world, b, q + 4 * s.world, o, w + 4 * s.world, mix);
        if (s.bones >= 0) this.turnBones(a, p + 4 * BONES, b, q + 4 * BONES, o, w + 4 * BONES, mix); }
      off = this.base + 4 * w; this.stats.blocks++;
    }
    this.blocks.set(id, off); return off;
  }

  // 3x4 matrices, rows (r0 r1 r2 t). A turn over about 10 degrees goes along the rotation. False: small, or not a rotation (then the mean stays).
  turn(a, p, b, q, o, w, mix) {
    let big = 0; for (let r = 0; r < 12; r += 4) for (let c = 0; c < 3; c++) { const d = Math.abs(a[p + r + c] - b[q + r + c]); if (d > big) big = d; }
    if (!(big > 0.18)) return false;
    const R = this.mat;
    for (let i = 0; i < 3; i++) for (let j = 0; j < 3; j++) R[3 * i + j] = b[q + 4 * i] * a[p + 4 * j] + b[q + 4 * i + 1] * a[p + 4 * j + 1] + b[q + 4 * i + 2] * a[p + 4 * j + 2];   // now * before^T
    if (!half(R, 0, 9, mix)) return false;
    for (let i = 0; i < 3; i++) for (let c = 0; c < 3; c++) o[w + 4 * i + c] = R[9 + 3 * i] * a[p + c] + R[10 + 3 * i] * a[p + 4 + c] + R[11 + 3 * i] * a[p + 8 + c];
    return true;
  }
  // Bones: a bone that turns far does so about its own joint, which moves with the first bone (a car's body, a man's hips), so the turn is taken
  // in the first bone's frame, where the joint stands still: M = first . T(joint) . turn . T(-joint).
  turnBones(a, p, b, q, o, w, mix) {
    const first = this.turn(a, p, b, q, o, w, mix), G = this.mat; void first;
    for (let e = 12; e < 4 * (256 - BONES); e += 12) {
      let big = 0; for (let r = 0; r < 12; r += 4) for (let c = 0; c < 3; c++) { const d = Math.abs(a[p + e + r + c] - b[q + e + r + c]); if (d > big) big = d; }
      if (!(big > 0.18)) continue;
      // L0, L1: the bone in the first bone's frame, before and now (first bone: a rotation, so its inverse is its transpose)
      rel(a, p, p + e, G, 0); rel(b, q, q + e, G, 12);
      for (let i = 0; i < 3; i++) for (let j = 0; j < 3; j++) G[24 + 3 * i + j] = G[12 + 4 * i] * G[4 * j] + G[13 + 4 * i] * G[4 * j + 1] + G[14 + 4 * i] * G[4 * j + 2];
      if (!half(G, 24, 33, mix)) continue;
      // joint x with x = Q x + d (least squares through the axis): x = (d + cot(t/2) u x d) / 2 for d across the axis
      const Q = 24, dx = G[15] - (G[Q] * G[3] + G[Q + 1] * G[7] + G[Q + 2] * G[11]), dy = G[19] - (G[Q + 3] * G[3] + G[Q + 4] * G[7] + G[Q + 5] * G[11]), dz = G[23] - (G[Q + 6] * G[3] + G[Q + 7] * G[7] + G[Q + 8] * G[11]);
      let ux = G[Q + 7] - G[Q + 5], uy = G[Q + 2] - G[Q + 6], uz = G[Q + 3] - G[Q + 1]; const s2 = Math.hypot(ux, uy, uz), tr = G[Q] + G[Q + 4] + G[Q + 8];
      if (s2 < 1e-3) continue; ux /= s2; uy /= s2; uz /= s2;
      const along = dx * ux + dy * uy + dz * uz, ex = dx - along * ux, ey = dy - along * uy, ez = dz - along * uz, cot = s2 / Math.max(1e-6, 3 - tr);   // sin/(1-cos)
      const jx = 0.5 * (ex + cot * (uy * ez - uz * ey)), jy = 0.5 * (ey + cot * (uz * ex - ux * ez)), jz = 0.5 * (ez + cot * (ux * ey - uy * ex));
      // half turn about the joint, plus half of the slide along the axis
      const H = 33, L = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], jv = [jx, jy, jz], al = [along * ux * mix, along * uy * mix, along * uz * mix];
      for (let i = 0; i < 3; i++) {
        for (let c = 0; c < 4; c++) L[4 * i + c] = G[H + 3 * i] * G[c] + G[H + 3 * i + 1] * G[4 + c] + G[H + 3 * i + 2] * G[8 + c];
        L[4 * i + 3] += jv[i] + al[i] - (G[H + 3 * i] * jx + G[H + 3 * i + 1] * jy + G[H + 3 * i + 2] * jz);
      }
      for (let i = 0; i < 3; i++) for (let c = 0; c < 4; c++) o[w + e + 4 * i + c] = o[w + 4 * i] * L[c] + o[w + 4 * i + 1] * L[4 + c] + o[w + 4 * i + 2] * L[8 + c] + (c === 3 ? o[w + 4 * i + 3] : 0);
    }
  }
}
// inverse(first) . bone, both 3x4 rows, first a rotation
function rel(m, f, k, G, g) {
  for (let i = 0; i < 3; i++) { for (let c = 0; c < 4; c++) G[g + 4 * i + c] = m[f + i] * (m[k + c] - (c === 3 ? m[f + 3] : 0)) + m[f + 4 + i] * (m[k + 4 + c] - (c === 3 ? m[f + 7] : 0)) + m[f + 8 + i] * (m[k + 8 + c] - (c === 3 ? m[f + 11] : 0)); }
}
// G[h..] = the rotation G[g..] (3x3 rows) taken `mix` of the way. False when it is not a rotation, or a turn too near half a circle to know which way.
function half(G, g, h, mix) {
  for (let i = 0; i < 3; i++) { const l = G[g + 3 * i] ** 2 + G[g + 3 * i + 1] ** 2 + G[g + 3 * i + 2] ** 2; if (!(l > 0.94 && l < 1.06)) return false; }
  const cos = Math.min(1, Math.max(-1, (G[g] + G[g + 4] + G[g + 8] - 1) / 2)), t = Math.acos(cos), s = Math.sin(t);
  if (!(t > 0.05 && t < 3.0) || s < 0.1) return false;
  const x = (G[g + 7] - G[g + 5]) / (2 * s), y = (G[g + 2] - G[g + 6]) / (2 * s), z = (G[g + 3] - G[g + 1]) / (2 * s); if (Math.abs(x * x + y * y + z * z - 1) > 0.1) return false;
  const C = Math.cos(t * mix), S = Math.sin(t * mix), V = 1 - C;
  G[h] = C + x * x * V; G[h + 1] = x * y * V - z * S; G[h + 2] = x * z * V + y * S; G[h + 3] = y * x * V + z * S; G[h + 4] = C + y * y * V; G[h + 5] = y * z * V - x * S;
  G[h + 6] = z * x * V - y * S; G[h + 7] = z * y * V + x * S; G[h + 8] = C + z * z * V; return true;
}
root.MidFrame = MidFrame; root.midRows = constRows; root.MID_NONE = NONE;
if (typeof module !== 'undefined') module.exports = { MidFrame, constRows, NONE };
})(typeof globalThis !== 'undefined' ? globalThis : self);
