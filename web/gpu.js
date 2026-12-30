// Runs the packets host/gpu.c publishes (host/gpu.h ABI 10; the numbers below mirror it) with WebGPU, on the page's thread
// or in a dedicated worker (OffscreenCanvas). ABI 9: d3d9.c interns pipelines and bind groups (GPU_PIPE / GPU_BINDS, once
// each) and sends ~30-word draw records, so a draw here is array lookups, number compares and the WebGPU calls.
// Ported from payne2-RE web/gpu.js (ABI 5) and widened for Mafia II's D3D9 renderer: vertex streams with instancing,
// stencil, depth bias, separate alpha blend, float / BC / depth formats (NVIDIA PCF: depth textures sampled with a
// comparison sampler), mip/cube/volume render targets, StretchRect blits, readbacks and occlusion/event queries.
// Shaders arrive as WGSL from host/sm3.c; the vertex inputs are retyped here to the declaration's element types.
'use strict';
const GPU_ABI = 10, GPU_SLOTS = 3, GPU_STAGES = 16, GPU_STREAMS = 16, GPU_VC_BYTES = 4096, GPU_PC_BYTES = 3584, GPU_UM_BYTES = 256;
const GPU_TARGET = 1, GPU_CLEAR = 2, GPU_PRESENT = 3, GPU_DRAW = 4, GPU_SHADER = 5, GPU_DECL = 6, GPU_TEXTURE = 7,
  GPU_TEXDATA = 8, GPU_FREE = 9, GPU_GAMMA = 10, GPU_READ = 11, GPU_CUBE = 12, GPU_VOLUME = 13, GPU_BUF = 14,
  GPU_BUFDATA = 15, GPU_BLIT = 16, GPU_QUERY = 17, GPU_PIPE = 18, GPU_BINDS = 19, GPU_UNPIPE = 20, GPU_UNBINDS = 21, GPU_RESTORE = 22,
  GPU_OWN_STORE = 23, GPU_OWN_RESTORE = 24;
const GPU_NODS = 0xffffffff;
// GPU_DRAW record words (host/gpu.h X_*).
const X_PIPE = 0, X_BINDS = 1, X_UV = 2, X_UP = 3, X_UM = 4, X_RT = 5, X_RTL = 6, X_DS = 7, X_SRGB = 8, X_VP = 9, X_SC = 15,
  X_SREF = 19, X_BF = 20, X_COUNT = 21, X_FIRST = 22, X_BASEV = 23, X_NINST = 24, X_IB = 25, X_IFMT = 26, X_IOFF = 27,
  X_SMASK = 28, X_STREAM = 29;
// D_* words of a GPU_PIPE / GPU_BINDS definition (host/gpu.h enum order).
const D_TOPO = 0, D_COUNT = 1, D_FIRST = 2, D_BASEV = 3, D_NINST = 4, D_VS = 5, D_PS = 6, D_DECL = 7, D_RT = 8, D_RTL = 9,
  D_DS = 10, D_VP = 11, D_SC = 17, D_ZEN = 21, D_ZWRITE = 22, D_ZFUNC = 23, D_CULL = 24, D_BLEND = 25, D_SRCB = 26,
  D_DSTB = 27, D_BOP = 28, D_SEPA = 29, D_SRCBA = 30, D_DSTBA = 31, D_BOPA = 32, D_BFACTOR = 33, D_CWRITE = 34,
  D_STEN = 35, D_SFAIL = 36, D_SZFAIL = 37, D_SPASS = 38, D_SFUNC = 39, D_SREF = 40, D_SMASK = 41, D_SWMASK = 42,
  D_TWOSIDED = 43, D_CSFAIL = 44, D_CSZFAIL = 45, D_CSPASS = 46, D_CSFUNC = 47, D_SBIAS = 49, D_SRGBW = 50,
  D_UOFF = 51, D_IB = 52, D_IFMT = 53, D_IOFF = 54, D_STREAM = 55, D_TEX = 55 + 16 * 4, D_TEXN = 12, D_N = D_TEX + 16 * 12;
const S_BUF = 0, S_OFF = 1, S_STRIDE = 2, S_STEP = 3;
const T_ID = 0, T_AU = 1, T_AV = 2, T_AW = 3, T_MAG = 4, T_MIN = 5, T_MIP = 6, T_ANISO = 7, T_LODBIAS = 8, T_MAXLEVEL = 9,
  T_BORDER = 10, T_SRGB = 11;
// GpuBox in u32 words (host/gpu.h): the game writes abi, seq, presents, w_wait; the page writes done, shown, reads,
// queries, r_wait on their own 128-byte line; then GPU_SLOTS GpuPackets of 10 words.
const B_ABI = 0, B_SEQ = 1, B_PRESENTS = 2, B_WWAIT = 3, B_DONE = 32, B_SHOWN = 33, B_READS = 34, B_QUERIES = 35,
  B_RWAIT = 36, B_GEN = 37, B_OWN = 38, B_PERIOD = 39, B_SLOT = 64, B_SLOTN = 10;
// The page's side of the wait/notify protocol (host/gpu.c page_wait / gpu_submit). tools/gpu/mailbox_test.mjs drives
// these against the real publisher. Notify only when a game thread is parked (w_wait).
const GPU_SPIN = 64;
function ringNotify(h, box, word) { if (Atomics.load(h, box + B_WWAIT) !== 0) Atomics.notify(h, box + word); }
// Worker only (never the browser's main thread): a few microseconds of polling before parking.
function ringSpin(h, box, seq) {
  for (let k = 0; k < GPU_SPIN; k++) if (Atomics.load(h, box + B_SEQ) !== seq) return true;
  return false;
}
// Park on seq with r_wait raised so gpu_submit notifies; a publish in between makes the wait return 'not-equal'.
function ringWait(h, box, seq, ms) {
  Atomics.store(h, box + B_RWAIT, 1);
  const w = Atomics.wait(h, box + B_SEQ, seq, ms);
  Atomics.store(h, box + B_RWAIT, 0);
  return w;
}
// A single pending Promise.race loser retains a reaction per frame until device loss.
// Detach each completed wait immediately. Only outstanding operations need cancellation.
function gpuWaitGroup() {
  const pending = new Set();
  let closed = false;
  function wait(op) {
    return new Promise((resolve, reject) => {
      if (closed) resolve(false);
      else pending.add(resolve);
      op.then(value => { pending.delete(resolve); resolve(value); },
              error => { pending.delete(resolve); reject(error); });
    });
  }
  function cancel() {
    closed = true;
    for (const resolve of pending) resolve(false);
    pending.clear();
  }
  return { wait, cancel };
}
async function ringWaitAsync(h, box, seq, cancel) {
  Atomics.store(h, box + B_RWAIT, 1);
  const r = Atomics.waitAsync(h, box + B_SEQ, seq);
  if (r.async) await (cancel ? cancel.wait(r.value) : r.value);
  Atomics.store(h, box + B_RWAIT, 0);
  return r.async;
}
// GF_* -> WebGPU texture format, bytes per texel (BC: per 4x4 block), BC block flag.
const GF = [
  ['bgra8unorm', 4], ['bc1-rgba-unorm', 8, 1], ['bc2-rgba-unorm', 16, 1], ['bc3-rgba-unorm', 16, 1],
  ['rgba16float', 8], ['rg16float', 4], ['r16float', 2], ['rgba32float', 16], ['rg32float', 8], ['r32float', 4],
  ['rgb10a2unorm', 4], ['rg32float', 8], ['depth24plus-stencil8', 4], [null, 0], ['rgba8snorm', 4]];
const GF_DEPTH = 12, GF_NONE = 13;
const SRGB_CORE = { 'bgra8unorm': 'bgra8unorm-srgb', 'rgba8unorm': 'rgba8unorm-srgb', 'bc1-rgba-unorm': 'bc1-rgba-unorm-srgb', 'bc2-rgba-unorm': 'bc2-rgba-unorm-srgb', 'bc3-rgba-unorm': 'bc3-rgba-unorm-srgb', 'astc-4x4-unorm': 'astc-4x4-unorm-srgb', 'etc2-rgba8unorm': 'etc2-rgba8unorm-srgb' };
const FLOAT32 = new Set(['rgba32float', 'rg32float', 'r32float']);

const CMP = [null, 'never', 'less', 'equal', 'less-equal', 'greater', 'not-equal', 'greater-equal', 'always'];
const BLEND = [null, 'zero', 'one', 'src', 'one-minus-src', 'src-alpha', 'one-minus-src-alpha', 'dst-alpha',
  'one-minus-dst-alpha', 'dst', 'one-minus-dst', 'src-alpha-saturated', null, null, 'constant', 'one-minus-constant'];
const BLENDOP = [null, 'add', 'subtract', 'reverse-subtract', 'min', 'max'];
const STENCILOP = [null, 'keep', 'zero', 'replace', 'increment-clamp', 'decrement-clamp', 'invert', 'increment-wrap', 'decrement-wrap'];
// D3DTADDRESS: WRAP, MIRROR, CLAMP, BORDER, MIRRORONCE. WebGPU has neither BORDER nor MIRRORONCE: BORDER samples clamp
// to the edge and the pixel shader variant blends to D3DSAMP_BORDERCOLOR (host/sm3.c emit_tex); MIRRORONCE clamps.
const ADDRESS = [null, 'repeat', 'mirror-repeat', 'clamp-to-edge', 'clamp-to-edge', 'clamp-to-edge'];
const TOPO = [null, 'point-list', 'line-list', 'line-strip', 'triangle-list', 'triangle-strip'];
// D3DDECLTYPE -> [vertex format, WGSL input type, expression turning i.vK_r into the vec4f the shader reads]
const VTYPE = [
  ['float32'], ['float32x2'], ['float32x3'], ['float32x4'], ['unorm8x4-bgra'],
  ['uint8x4', 'vec4u', r => `vec4f(${r})`],                                       // UBYTE4
  ['sint16x2', 'vec2i', r => `vec4f(vec2f(${r}), 0.0, 1.0)`],                     // SHORT2
  ['sint16x4', 'vec4i', r => `vec4f(${r})`],                                      // SHORT4
  ['unorm8x4'], ['snorm16x2'], ['snorm16x4'], ['unorm16x2'], ['unorm16x4'],
  ['uint32', 'u32', r => `vec4f(f32(${r} & 1023u), f32((${r} >> 10u) & 1023u), f32((${r} >> 20u) & 1023u), 1.0)`],   // UDEC3
  ['uint32', 'u32', r => `vec4f(max(vec3f(f32(bitcast<i32>(${r} << 22u) >> 22u), f32(bitcast<i32>(${r} << 12u) >> 22u), f32(bitcast<i32>(${r} << 2u) >> 22u)) / 511.0, vec3f(-1.0)), 1.0)`],  // DEC3N
  ['float16x2'], ['float16x4']];
const VSIZE = [4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8];

// Rewrite host/sm3.c ABI-10 WGSL from 3 dynamic-offset uniform bindings to 2 read-only storage buffers
// (_draws: array<vec4u>, _pool: array<vec4f>) indexed by @builtin(instance_index) (passed to FS via flat @location(14)).
// Packs VO cp1 (vec2f) + fog (f32) into @location(13) cp1f: vec3f so total inter-stage locations stay at 15 (<= 16 even
// with @builtin(front_facing)). Preserves @invariant @builtin(position), D3DRS_DEPTHBIAS and d3d_rc def-constants verbatim.
const DT_COMP = ['x', 'y', 'z', 'w'];
// Pair-specialized VS->PS varying compaction: strips every VO @location field the paired PS never reads from VS,
// deletes dead assignments & clip-plane dot products, and safely localizes any rare VS RHS readback.
const VO_FIELDS = ['t0', 't1', 't2', 't3', 't4', 't5', 't6', 't7', 't8', 't9', 'c0', 'c1', 'cp0', 'cp1f', 'cp1', 'fog'];
function computePsVoMask(psCode) {
  const bi = psCode.indexOf('@fragment');
  const body = bi >= 0 ? psCode.slice(bi) : psCode;
  let mask = 0;
  for (let k = 0; k < VO_FIELDS.length; k++) {
    if (new RegExp(`\\bi\\.${VO_FIELDS[k]}\\b`).test(body)) mask |= (1 << k);
  }
  if (/\bi\._di\b/.test(body)) mask |= (1 << 16);
  return mask;
}
function compactPsVoWgsl(code, usedMask) {
  const m = code.match(/struct VO \{([^\n]+)\};/);
  if (!m) return code;
  const parts = m[1].split(',').map(s => s.trim()).filter(Boolean);
  const kept = [];
  for (const p of parts) {
    if (p.includes('@builtin(')) { kept.push(p); continue; }
    const fm = p.match(/\b(t[0-9]|c[01]|cp0|cp1f|cp1|fog|_di)\s*:/);
    if (!fm) { kept.push(p); continue; }
    const fn = fm[1];
    const bit = fn === '_di' ? 16 : VO_FIELDS.indexOf(fn);
    if (bit >= 0 && (usedMask & (1 << bit))) kept.push(p);
  }
  return code.replace(m[0], `struct VO { ${kept.join(', ')} };`);
}
function compactVsVoWgsl(code, usedMask, stats) {
  const m = code.match(/struct VO \{([^\n]+)\};/);
  if (!m) return code;
  const parts = m[1].split(',').map(s => s.trim()).filter(Boolean);
  const kept = [], dropped = [];
  let origLoc = 0, keptLoc = 0;
  for (const p of parts) {
    if (p.includes('@builtin(')) { kept.push(p); continue; }
    origLoc++;
    const fm = p.match(/\b(t[0-9]|c[01]|cp0|cp1f|cp1|fog|_di)\s*:/);
    if (!fm) { kept.push(p); keptLoc++; continue; }
    const fn = fm[1];
    const bit = fn === '_di' ? 16 : VO_FIELDS.indexOf(fn);
    if (bit >= 0 && (usedMask & (1 << bit))) { kept.push(p); keptLoc++; }
    else dropped.push(fn);
  }
  if (stats) { stats.voFieldsOrig += origLoc; stats.voFieldsKept += keptLoc; }
  if (!dropped.length) return code;
  let out = code.replace(m[0], `struct VO { ${kept.join(', ')} };`);
  const mi = out.indexOf('@vertex fn main');
  if (mi < 0) return out;
  const head = out.slice(0, mi);
  let body = out.slice(mi);
  // Strip clip-plane 6-dot branch when neither cp0 nor cp1/cp1f is used (or when cp0 is dropped and cp1f only holds fog).
  const dropCp0 = dropped.includes('cp0');
  const dropCp1 = dropped.includes('cp1f') || dropped.includes('cp1');
  if (dropCp0 && dropCp1) {
    const before = body.length;
    body = body.replace(/\s*if \(_um_afw != 0u\) \{[\s\S]*?\} else \{[\s\S]*?\}\n/, '\n');
    body = body.replace(/\s*if \(um\.af\.w != 0u\) \{[\s\S]*?\} else \{[\s\S]*?\}\n/, '\n');
    if (body.length < before) {
      if (stats) stats.voClipStripped++;
      body = body.replace(/^\s*let _um_afw = bitcast<vec4u>\(_pool\[_um \+ 2u\]\)\.w;\n/m, '');
    }
  } else if (dropCp0) {
    // PS reads fog (cp1f.z) without clip planes: still strip the clip-plane branch (fog is initialized separately).
    const before = body.length;
    body = body.replace(/\s*if \(_um_afw != 0u\) \{[\s\S]*?\} else \{[\s\S]*?\}\n/, '\n');
    body = body.replace(/\s*if \(um\.af\.w != 0u\) \{[\s\S]*?\} else \{[\s\S]*?\}\n/, '\n');
    if (body.length < before) {
      if (stats) stats.voClipStripped++;
      body = body.replace(/^\s*let _um_afw = bitcast<vec4u>\(_pool\[_um \+ 2u\]\)\.w;\n/m, '');
    }
  }
  for (const fn of dropped) {
    if (fn === '_di') {
      body = body.replace(/^\s*o\._di\s*=\s*[^;\n]+;\n/gm, '');
      continue;
    }
    // Remove SM1 color clamps before checking for RHS readbacks.
    if (fn === 'c0' || fn === 'c1') {
      body = body.replace(new RegExp(`^\\s*o\\.${fn}\\s*=\\s*clamp\\(o\\.${fn},\\s*vec4f\\(0\\.0\\),\\s*vec4f\\(1\\.0\\)\\);\\n`, 'gm'), '');
    }
    const allRefs = body.match(new RegExp(`\\bo\\.${fn}\\b`, 'g'));
    if (!allRefs) continue;
    const lineRe = new RegExp(`^\\s*o\\.${fn}(?:\\.[xyzw]+)?\\s*=[^;\\n]+;\\n`, 'gm');
    const simpleLines = body.match(lineRe);
    // Only delete lines if EVERY occurrence of o.<fn> is a simple standalone LHS assignment (no RHS readback, no inline multi-stmt).
    if (simpleLines && simpleLines.length === allRefs.length && !new RegExp(`=[^;\\n]*\\bo\\.${fn}\\b`).test(body)) {
      body = body.replace(lineRe, '');
    } else {
      const ty = fn === 'cp1f' ? 'vec3f' : fn === 'cp1' ? 'vec2f' : fn === 'fog' ? 'f32' : 'vec4f';
      body = body.replace('var o: VO;\n', `var o: VO;\n  var _d_${fn} = ${ty}(0.0);\n`);
      body = body.replace(new RegExp(`\\bo\\.${fn}\\b`, 'g'), `_d_${fn}`);
    }
  }
  if (stats) stats.voCompactMods++;
  return head + body;
}
function estTexBytes(w, h, d, layers, levels, bpt, isBc) {
  let tot = 0, mw = w, mh = h, md = d;
  for (let l = 0; l < levels; l++) {
    const sl = isBc ? (Math.ceil(mw / 4) * Math.ceil(mh / 4) * bpt) : (mw * mh * bpt);
    tot += sl * md * layers;
    mw = Math.max(1, mw >> 1); mh = Math.max(1, mh >> 1); md = Math.max(1, md >> 1);
  }
  return tot;
}
function dtWgsl(code, isPs) {
  let c = code;
  const hasUc = /\bstruct UC\b/.test(c);
  const hasUp = /\bstruct UP\b/.test(c);
  const hasD3dRc = /\bfn d3d_rc\(/.test(c);
  const usesUmAf = /\bum\.af\b/.test(c);
  const usesUmFog = /\bum\.fogc\b/.test(c);
  const usesUmAr = /\bum\.ar\b/.test(c);
  const psUsesUm = usesUmAf || usesUmFog || usesUmAr;
  const psNeedsDi = hasUp || psUsesUm;
  if (hasUc) c = c.replace(/struct UC \{ c: array<vec4f, \d+> \};\n@group\(0\) @binding\(0\) var<uniform> uc: UC;\n/, '');
  if (hasUp) c = c.replace(/struct UP \{ pc: array<vec4f, \d+> \};\n@group\(0\) @binding\(1\) var<uniform> up: UP;\n/, '');
  const hasDynUc = hasUc && (hasD3dRc || /\buc\.c\[(?!\d+\])/.test(c));
  const hasDynUp = hasUp && /\bup\.pc\[(?!\d+\])/.test(c);
  c = c.replace(
    /struct UM \{ hp: vec4f, fogc: vec4f, af: vec4u, ar: vec4f, cp: array<vec4f, 6> \};\n@group\(0\) @binding\(2\) var<uniform> um: UM;\n/,
    `@group(0) @binding(0) var<storage, read> _draws: array<vec4u>;\n@group(0) @binding(1) var<storage, read> _pool: array<vec4f>;\n` +
    (hasDynUc ? 'fn _vc(vb: u32, idx: u32) -> vec4f { let g = idx >> 4u; return _pool[bitcast<vec4u>(_pool[vb + (g >> 2u)])[g & 3u] + (idx & 15u)]; }\n' : '') +
    (hasDynUp ? 'fn _pc(pb: u32, idx: u32) -> vec4f { let g = idx >> 4u; return _pool[bitcast<vec4u>(_pool[pb + (g >> 2u)])[g & 3u] + (idx & 15u)]; }\n' : '') +
    (hasD3dRc ? 'var<private> _vb: u32;\n' : '')
  );
  if (!isPs) {
    const mainIdx0 = c.indexOf('@vertex fn main');
    const mainBody0 = mainIdx0 >= 0 ? c.slice(mainIdx0) : c;
    const voFields = ['@invariant @builtin(position) pos: vec4f', '@location(0) t0: vec4f'];
    for (let k = 1; k < 10; k++) if (new RegExp(`\\bo\\.t${k}\\b`).test(mainBody0)) voFields.push(`@location(${k}) t${k}: vec4f`);
    voFields.push('@location(10) c0: vec4f');
    if (/\bo\.c1\b/.test(mainBody0)) voFields.push('@location(11) c1: vec4f');
    voFields.push('@location(12) cp0: vec4f', '@location(13) cp1f: vec3f', '@location(14) @interpolate(flat) _di: u32');
    c = c.replace(/struct VO \{[^\n]+\};/, `struct VO { ${voFields.join(', ')} };`);
    c = c.replace(
      'struct VI { @builtin(vertex_index) vid: u32',
      'struct VI { @builtin(vertex_index) vid: u32, @builtin(instance_index) _di: u32'
    );
    const vcCounts = new Map(), vcWords = new Set();
    let vcOnlyG0 = true;
    if (hasUc) {
      for (const m of mainBody0.matchAll(/\buc\.c\[(\d+)\]/g)) {
        const n = +m[1];
        vcCounts.set(n, (vcCounts.get(n) || 0) + 1);
        vcWords.add(n >> 6);
        if (n >= 16) vcOnlyG0 = false;
      }
    }
    let vsPre =
      '@vertex fn main(i: VI) -> VO {\n' +
      '  let _dd = _draws[i._di * 2u];\n' +
      (hasUc && !(vcOnlyG0 && !hasDynUc) ? (hasD3dRc ? '  _vb = _dd.x;\n' : '  let _vb = _dd.x;\n') : '');
    if (hasUc && vcOnlyG0 && !hasDynUc && vcCounts.size > 0) {
      for (const [n, cnt] of [...vcCounts.entries()].sort((a, b) => a[0] - b[0])) {
        if (cnt >= 2) {
          const off = n & 15;
          vsPre += `  let _vc${n} = _pool[_dd.w${off ? ` + ${off}u` : ''}];\n`;
        }
      }
    } else {
      for (const w of [...vcWords].sort((a, b) => a - b)) {
        vsPre += `  let _vg${w} = bitcast<vec4u>(_pool[_vb + ${w}u]);\n`;
      }
      for (const [n, cnt] of [...vcCounts.entries()].sort((a, b) => a[0] - b[0])) {
        if (cnt >= 2) {
          const g = n >> 4, w = g >> 2, comp = DT_COMP[g & 3], off = n & 15;
          vsPre += `  let _vc${n} = _pool[_vg${w}.${comp}${off ? ` + ${off}u` : ''}];\n`;
        }
      }
    }
    vsPre +=
      '  let _um = _dd.z;\n' +
      '  let _um_hp = _pool[_um];\n' +
      '  let _um_afw = bitcast<vec4u>(_pool[_um + 2u]).w;\n' +
      '  var o: VO;\n' +
      '  o._di = i._di;\n' +
      '  o.cp1f.z = 1.0;\n';
    c = c.replace('@vertex fn main(i: VI) -> VO {\n  var o: VO;\n  o.fog = 1.0;\n', vsPre);
    if (hasUc) {
      const mainIdx = c.indexOf('@vertex fn main');
      const head = c.slice(0, mainIdx).replace(/\buc\.c\[([^\]]+)\]/g, '_vc(_vb, u32($1))');
      let body = c.slice(mainIdx).replace(/\buc\.c\[(\d+)\]/g, (_, ns) => {
        const n = +ns;
        if ((vcCounts.get(n) || 0) >= 2) return `_vc${n}`;
        if (vcOnlyG0 && !hasDynUc) {
          const off = n & 15;
          return off ? `_pool[_dd.w + ${off}u]` : `_pool[_dd.w]`;
        }
        const g = n >> 4, w = g >> 2, comp = DT_COMP[g & 3], off = n & 15;
        return off ? `_pool[_vg${w}.${comp} + ${off}u]` : `_pool[_vg${w}.${comp}]`;
      });
      if (hasDynUc) body = body.replace(/\buc\.c\[([^\]]+)\]/g, '_vc(_vb, u32($1))');
      c = head + body;
    }
    c = c.replace(/\bo\.fog = /g, 'o.cp1f.z = ');
    c = c.replace(
      '  if (um.af.w != 0u) {\n' +
      '    o.cp0 = vec4f(dot(o.pos, um.cp[0]), dot(o.pos, um.cp[1]), dot(o.pos, um.cp[2]), dot(o.pos, um.cp[3]));\n' +
      '    o.cp1 = vec2f(dot(o.pos, um.cp[4]), dot(o.pos, um.cp[5]));\n' +
      '  } else {\n    o.cp0 = vec4f(0.0);\n    o.cp1 = vec2f(0.0);\n  }\n' +
      '  o.pos.x = o.pos.x + um.hp.x * o.pos.w;\n  o.pos.y = o.pos.y - um.hp.y * o.pos.w;\n' +
      '  o.pos.z = o.pos.z + um.hp.z * o.pos.w;\n',
      '  if (_um_afw != 0u) {\n' +
      '    o.cp0 = vec4f(dot(o.pos, _pool[_um + 4u]), dot(o.pos, _pool[_um + 5u]), dot(o.pos, _pool[_um + 6u]), dot(o.pos, _pool[_um + 7u]));\n' +
      '    o.cp1f.x = dot(o.pos, _pool[_um + 8u]); o.cp1f.y = dot(o.pos, _pool[_um + 9u]);\n' +
      '  } else {\n    o.cp0 = vec4f(0.0);\n    o.cp1f.x = 0.0; o.cp1f.y = 0.0;\n  }\n' +
      '  o.pos.x = o.pos.x + _um_hp.x * o.pos.w;\n  o.pos.y = o.pos.y - _um_hp.y * o.pos.w;\n' +
      '  o.pos.z = o.pos.z + _um_hp.z * o.pos.w;\n'
    );
  } else {
    const fields = ['@invariant @builtin(position) pos: vec4f'];
    for (let k = 0; k < 10; k++) if (new RegExp(`\\bi\\.t${k}\\b`).test(c)) fields.push(`@location(${k}) t${k}: vec4f`);
    if (/\bi\.c0\b/.test(c)) fields.push('@location(10) c0: vec4f');
    if (/\bi\.c1\b/.test(c)) fields.push('@location(11) c1: vec4f');
    if (/\bi\.cp0\b/.test(c)) fields.push('@location(12) cp0: vec4f');
    if (/\bi\.cp1\b|\bi\.fog\b/.test(c)) fields.push('@location(13) cp1f: vec3f');
    if (psNeedsDi) fields.push('@location(14) @interpolate(flat) _di: u32');
    c = c.replace(/struct VO \{[^\n]+\};/, `struct VO { ${fields.join(', ')} };`);
    const pcCounts = new Map(), pcWords = new Set();
    if (hasUp) {
      for (const m of c.matchAll(/\bup\.pc\[(\d+)\]/g)) {
        const n = +m[1];
        pcCounts.set(n, (pcCounts.get(n) || 0) + 1);
        pcWords.add(n >> 6);
      }
    }
    let psPre = '';
    if (psNeedsDi) {
      const psNeedPb = hasUp && (hasDynUp || [...pcWords].some(w => w > 0));
      const psNeedDd = psNeedPb || psUsesUm;
      if (psNeedDd) psPre += '  let _dd = _draws[i._di * 2u];\n';
      if (hasUp) {
        if (psNeedPb) psPre += '  let _pb = _dd.y;\n';
        for (const w of [...pcWords].sort((a, b) => a - b)) {
          // w === 0 (pc[0..63], 98%+ of PS constants) is pre-dereferenced in _draws[i._di*2u+1u] — eliminates 1 dependent storage hop per pixel!
          if (w === 0) psPre += '  let _pg0 = _draws[i._di * 2u + 1u];\n';
          else psPre += `  let _pg${w} = bitcast<vec4u>(_pool[_pb + ${w}u]);\n`;
        }
        for (const [n, cnt] of [...pcCounts.entries()].sort((a, b) => a[0] - b[0])) {
          if (cnt >= 2) {
            const g = n >> 4, w = g >> 2, comp = DT_COMP[g & 3], off = n & 15;
            psPre += `  let _pc${n} = _pool[_pg${w}.${comp}${off ? ` + ${off}u` : ''}];\n`;
          }
        }
      }
      if (psUsesUm) {
        psPre += '  let _um = _dd.z;\n';
        if (usesUmAf) psPre += '  let _um_af = bitcast<vec4u>(_pool[_um + 2u]);\n';
      }
    }
    c = c.replace(/(@fragment fn main\(i: VO[^\n]*\) -> @location\(0\) vec4f \{\n)/, '$1' + psPre);
    if (hasUp) {
      c = c.replace(/\bup\.pc\[(\d+)\]/g, (_, ns) => {
        const n = +ns;
        if ((pcCounts.get(n) || 0) >= 2) return `_pc${n}`;
        const g = n >> 4, w = g >> 2, comp = DT_COMP[g & 3], off = n & 15;
        return off ? `_pool[_pg${w}.${comp} + ${off}u]` : `_pool[_pg${w}.${comp}]`;
      });
      if (hasDynUp) c = c.replace(/\bup\.pc\[([^\]]+)\]/g, '_pc(_pb, u32($1))');
    }
    if (usesUmAf) c = c.replace(/\bum\.af\b/g, '_um_af');
    if (usesUmFog) c = c.replace(/\bum\.fogc\b/g, '_pool[_um + 1u]');
    if (usesUmAr) c = c.replace(/\bum\.ar\b/g, '_pool[_um + 3u]');
    c = c.replace(/\bi\.fog\b/g, 'i.cp1f.z');
    c = c.replace(/\bi\.cp1\.x\b/g, 'i.cp1f.x');
    c = c.replace(/\bi\.cp1\.y\b/g, 'i.cp1f.y');
  }
  return c;
}
globalThis.rnDtWgsl = dtWgsl;

// Always-on semantic GPU fast-path helpers:
// Analyze PS for discard / frag_depth, and detect single purely-uniform discards (e.g. shadow pass PS 17830)
// so depth-only passes can drop the fragment stage (enabling hardware Double-Speed-Z / TBDR HSR) and strip VS outputs.
function semAnalyzePs(code) {
  const discMatches = code.match(/\bdiscard\s*;/g);
  const hasDiscard = !!discMatches;
  const hasFragDepth = /@builtin\s*\(\s*frag_depth\s*\)/.test(code);
  if (!hasDiscard || discMatches.length !== 1) return { hasDiscard, hasFragDepth, uniformDiscard: null };
  const lines = code.split('\n');
  let lastDisc = -1;
  for (let i = 0; i < lines.length; i++) if (lines[i].includes('discard;')) lastDisc = i;
  const prefix = lines.slice(0, lastDisc + 1).join('\n');
  if (/\btextureSample|\btextureLoad|\bi\.t\d|\bi\.c\d|\bi\.cp|\bi\.pos|\bi\.fog|\bum\.af\b/.test(prefix)) {
    return { hasDiscard: true, hasFragDepth, uniformDiscard: null };
  }
  const consts = new Map();
  for (const m of prefix.matchAll(/\bconst\s+(k\d+)\s*=\s*vec4f\(([^)]+)\)/g)) {
    const vals = m[2].split(',').map(s => Number(s.trim()));
    if (vals.length === 4 && vals.every(Number.isFinite)) consts.set(m[1], vals);
  }
  const ci = { x: 0, y: 1, z: 2, w: 3 };
  const bi = prefix.indexOf('@fragment');
  const body = bi >= 0 ? prefix.slice(bi) : prefix;
  const regC = new Map();
  for (const m of body.matchAll(/\b(r\d+)\.([xyzw])\s*=\s*(k\d+)\.([xyzw])\s*;/g)) {
    const cv = consts.get(m[3]);
    if (cv) regC.set(m[1] + '.' + m[2], cv[ci[m[4]]]);
  }
  const mSub = body.match(/\b(r\d+)\s*=\s*\(\s*(r\d+)\.([xyzw])\3{3}\s*\+\s*\(-up\.pc\[(\d+)\]\.([xyzw])\5{3}\)\s*\)\s*;[\s\S]*?if\s*\(\s*any\(\s*\1\.xyz\s*<\s*vec3f\(0\.0\)\s*\)\s*\)\s*\{\s*discard\s*;\s*\}/);
  if (mSub) {
    const cVal = regC.get(mSub[2] + '.' + mSub[3]);
    if (cVal !== undefined) return { hasDiscard: true, hasFragDepth, uniformDiscard: { reg: Number(mSub[4]), comp: ci[mSub[5]], op: 'gt', thresh: cVal } };
  }
  return { hasDiscard: true, hasFragDepth, uniformDiscard: null };
}
function semStripVsPosOnly(code) {
  const m = code.match(/struct VO \{([^}]+)\};/);
  if (!m) return code;
  const fields = m[1]
    .replace(/@invariant\s*/g, '')
    .replace(/@builtin\([^)]*\)\s*/g, '')
    .replace(/@location\(\d+\)\s*/g, '')
    .replace(/@interpolate\([^)]*\)\s*/g, '');
  return code
    .replace(/struct VO \{[^}]+\};/, `struct _VO {${fields}};`)
    .replace(/@vertex fn main\(([^)]*)\)\s*->\s*VO\s*\{/, '@vertex fn main($1) -> @invariant @builtin(position) vec4f {')
    .replace(/\bvar o:\s*VO\s*;/g, 'var o: _VO;')
    .replace(/\breturn o\s*;/g, 'return o.pos;');
}
function semEvalUniformDiscard(ud, h, f32, uniBase, upOff, useDt) {
  if (!ud || upOff === 0xffffffff) return false;
  const uw = uniBase >>> 2;
  let val;
  if (useDt) {
    const g = ud.reg >>> 4, w = g >>> 2;
    const grpVec4 = h[uw + (upOff >>> 2) + (w << 2) + (g & 3)];
    val = f32[uw + ((grpVec4 + (ud.reg & 15)) << 2) + ud.comp];
  } else {
    val = f32[uw + (upOff >>> 2) + (ud.reg << 2) + ud.comp];
  }
  return ud.op === 'gt' ? (val > ud.thresh) : (val < ud.thresh);
}

// Compact non-relative VS/PS uniform arrays (uc.c[] / up.pc[]) in non-bundle mode to only the registers each shader
// actually reads, in sorted index order. Runs in lockstep with host/d3d9.c sm3_parse_cmap() before compatSrgb/PCF4.
function compactUniforms(code, isPs) {
  const prefix = isPs ? 'up.pc[' : 'uc.c[';
  const re = isPs ? /\bup\.pc\[([^\]]+)\]/g : /\buc\.c\[([^\]]+)\]/g;
  const used = new Uint8Array(256);
  let rel = false, m;
  while ((m = re.exec(code))) {
    if (!/^\d+$/.test(m[1])) { rel = true; break; }
    const v = +m[1];
    if (v >= 256) { rel = true; break; }
    used[v] = 1;
  }
  if (rel) return code;
  const map = new Int16Array(256).fill(-1);
  let count = 0;
  for (let i = 0; i < 256; i++) if (used[i]) map[i] = count++;
  if (count === 0) return code;
  code = isPs
    ? code.replace(/struct UP \{ pc: array<vec4f, \d+> \};/, `struct UP { pc: array<vec4f, ${count}> };`)
    : code.replace(/struct UC \{ c: array<vec4f, \d+> \};/, `struct UC { c: array<vec4f, ${count}> };`);
  return code.replace(re, (_, idx) => `${prefix}${map[+idx]}]`);
}

// opts.toyotaShadows (low-end GPUs): the game's shadow filter takes 8-28 manual compare taps per pixel on top of the
// sampler's own comparison. Keep the first 4 per (texture, sampler) pair and give every later one on that pair their mean,
// so the shader's weighted sum stays in range and no shadow map loses its lookup. The seed's taps are straight-line code;
// a kept tap under a branch would make that mean wrong.
function collapseShadowPcf4(code) {
  const re = /\btextureSampleCompare(?:Level)?\(\s*(\w+)\s*,\s*(\w+)\s*,/g;
  const pairs = new Map();
  let out = '', last = 0, m;
  while ((m = re.exec(code))) {
    let d = 0, i = m.index;
    for (; i < code.length; i++) { if (code[i] === '(') d++; else if (code[i] === ')' && --d === 0) break; }
    const key = m[1] + '_' + m[2];
    let t = pairs.get(key);
    if (!t) pairs.set(key, t = { n: 0, id: pairs.size });
    const call = code.slice(m.index, i + 1);
    out += code.slice(last, m.index) + (t.n++ < 4 ? `_pcfk${t.id}(${call})` : `(_pcfs${t.id} * 0.25)`);
    re.lastIndex = last = i + 1;
  }
  const cut = [...pairs.values()].filter(t => t.n > 4);
  if (!cut.length) return code;
  out += code.slice(last);
  for (const t of pairs.values()) {
    if (t.n <= 4) out = out.replaceAll(`_pcfk${t.id}(`, '(');
    else out += `\nvar<private> _pcfs${t.id}: f32;\nfn _pcfk${t.id}(v: f32) -> f32 { _pcfs${t.id} += v; return v; }\n`;
  }
  return out;
}

// Compatibility mode: WGSL for D3DSAMP_SRGBTEXTURE / D3DRS_SRGBWRITEENABLE without sRGB views. Every colour sample of sampler N
// goes through _srgbd(c, N) (decode when bit N of um.af.z is set); the pixel shader's result is encoded when bit 16 is set.
// Filtering then happens before the decode and blending after the encode: close to, not exactly, what D3D9 does.
// `flat` becomes `flat, either` (compatibility mode has no provoking vertex; the flat values here are per draw).
function compatSrgb(code, isPs) {
  code = code.replace(/@interpolate\(flat\)/g, '@interpolate(flat, either)');
  if (!isPs) return code;
  const depth = new Set([...code.matchAll(/var x(\d+)\s*:\s*texture_depth/g)].map(m => m[1]));
  const wrap = c => {
    const re = /\btextureSample(?:Level|Bias)?\(x(\d+),/g;
    let out = '', last = 0, m;
    while ((m = re.exec(c))) {
      let d = 0, i = m.index;
      for (; i < c.length; i++) { if (c[i] === '(') d++; else if (c[i] === ')' && --d === 0) break; }
      const inner = c.slice(m.index + m[0].length, i);
      const call = m[0] + wrap(inner) + ')';
      out += c.slice(last, m.index) + (depth.has(m[1]) ? call : `_srgbd(${call}, ${m[1]}u)`);
      last = re.lastIndex = i + 1;
    }
    return out + c.slice(last);
  };
  const helpers = 'fn _srgbd(c: vec4f, n: u32) -> vec4f {\n  if (((um.af.z >> n) & 1u) == 0u) { return c; }\n' +
    '  return vec4f(select(pow((c.rgb + 0.055) / 1.055, vec3f(2.4)), c.rgb / 12.92, c.rgb <= vec3f(0.04045)), c.a);\n}\n';
  const enc = '  if ((um.af.z & 0x10000u) != 0u) { let l = max(c.rgb, vec3f(0.0)); ' +
    'c = vec4f(select(1.055 * pow(l, vec3f(1.0 / 2.4)) - 0.055, l * 12.92, l <= vec3f(0.0031308)), c.a); }\n';
  code = wrap(code).replace(/(var<uniform> um: UM;\n)/, '$1' + helpers);
  const k = code.lastIndexOf('  return c;\n}');
  return k < 0 ? code : code.slice(0, k) + enc + code.slice(k);
}

// Dual-GPU laptops (Windows/Linux Chrome and Edge, D3D12/Vulkan) hand out the integrated GPU unless asked; Safari and
// single-GPU machines ignore the hint. A null answer (no high-performance adapter) retries with the default request, then
// with WebGPU compatibility mode: Chrome's D3D11 / OpenGL ES adapters for GPUs it refuses a core D3D12/Vulkan/Metal one.
async function gpuAdapter(forceCompat) {
  if (!navigator.gpu) throw new Error('WebGPU: no navigator.gpu');
  // forceCompat (?gpucompat=1): a compatibility-mode device on any GPU, to test that path on a core-capable machine.
  const ask = async o => { try { return await navigator.gpu.requestAdapter(o); } catch { return null; } };   // a rejected option is not the end of the list
  const a = (forceCompat && await ask({ featureLevel: 'compatibility' })) ||
    await ask({ powerPreference: 'high-performance' }) || await ask() || await ask({ featureLevel: 'compatibility' });
  if (!a) throw new Error('WebGPU: no adapter');
  return a;
}
// Compatibility-mode devices start with storage buffers/textures off in the vertex and fragment stages; ask for what the
// adapter offers. On core adapters these equal the per-stage limits already granted; browsers without the keys skip them.
const STAGE_LIMITS = ['maxStorageBuffersInVertexStage', 'maxStorageBuffersInFragmentStage', 'maxStorageTexturesInVertexStage',
  'maxStorageTexturesInFragmentStage'];
function stageLimits(adapter) {
  const r = {};
  for (const k of STAGE_LIMITS) if (adapter.limits[k] !== undefined) r[k] = adapter.limits[k];
  return r;
}

// M: {HEAPU8, HEAP32, HEAPU32, wasmMemory?, _rn_gpu_mailbox()}. report(line). onFirst(): first frame shown.
// Present shaders (startGpu: screenMod). Kept in one place so tools/gpu/screen_check.html tests the shipped code.
const SCREEN_WGSL = /* wgsl */`
@group(0) @binding(0) var src: texture_2d<f32>;
@group(0) @binding(1) var lut: texture_2d<f32>;
@group(0) @binding(2) var samp: sampler;
struct VOut { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@vertex fn vs(@builtin(vertex_index) i: u32) -> VOut {
  let xy = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return VOut(vec4f(xy * 2.0 - 1.0, 0.0, 1.0), vec2f(xy.x, 1.0 - xy.y));
}
// D3D9 gamma ramp (SetGammaRamp) as a 256-entry LUT, applied last.
fn ramp(t: vec3f) -> vec4f {
  let c = clamp(vec3i(t * 255.0 + 0.5), vec3i(0), vec3i(255));
  return vec4f(textureLoad(lut, vec2i(c.x, 0), 0).r, textureLoad(lut, vec2i(c.y, 0), 0).g, textureLoad(lut, vec2i(c.z, 0), 0).b, 1.0);
}
@fragment fn fs(in: VOut) -> @location(0) vec4f {
  return ramp(textureSampleLevel(src, samp, in.uv, 0.0).rgb);
}
// Exact area (pixel-mixing) resample for a canvas smaller than the frame: every source texel contributes by the
// fraction of the output pixel it covers, so 1-px lines and alpha-tested edges keep their weight at any ratio
// (one bilinear tap at 1.5x weights texels 0.75/0.25/0.75/... and drops or doubles thin features).
fn area(c: vec2f, ratio: vec2f) -> vec3f {
  let sd = vec2i(textureDimensions(src));
  let x0 = c - 0.5 * ratio;                // footprint [x0, x1) in source texels around the pixel's centre c
  let x1 = x0 + ratio;
  let i0 = vec2i(floor(x0));
  let n = min(vec2i(ceil(x1)) - i0, vec2i(8));
  var acc = vec3f(0.0);
  var wsum = 0.0;
  for (var j = 0; j < n.y; j++) {
    let ty = f32(i0.y + j);
    let wy = max(0.0, min(x1.y, ty + 1.0) - max(x0.y, ty));
    for (var k = 0; k < n.x; k++) {
      let tx = f32(i0.x + k);
      let wx = max(0.0, min(x1.x, tx + 1.0) - max(x0.x, tx));
      let w = wx * wy;
      acc += w * textureLoad(src, clamp(i0 + vec2i(k, j), vec2i(0), sd - 1), 0).rgb;
      wsum += w;
    }
  }
  return acc / max(wsum, 1e-6);
}
// FXAA 3.11 Quality (T. Lottes, NVIDIA 2011), preset 39 search steps, run at the frame's own resolution on the
// gamma-encoded back buffer. Sharp settings: subpix 0.25 (default 0.75), edge threshold 0.125, min 0.0625.
const FX_SUBPIX = 0.25;
const FX_EDGE = 0.125;
const FX_EDGE_MIN = 0.0625;
fn lum(c: vec3f) -> f32 { return dot(c, vec3f(0.299, 0.587, 0.114)); }
fn L(p: vec2f) -> f32 { return lum(textureSampleLevel(src, samp, p, 0.0).rgb); }
fn fxaa(uv: vec2f) -> vec3f {
  let rcp = 1.0 / vec2f(textureDimensions(src));
  var posM = uv;
  let rgbM = textureSampleLevel(src, samp, posM, 0.0).rgb;
  let lumaM = lum(rgbM);
  var lumaS = lum(textureSampleLevel(src, samp, posM, 0.0, vec2i(0, 1)).rgb);
  let lumaE = lum(textureSampleLevel(src, samp, posM, 0.0, vec2i(1, 0)).rgb);
  var lumaN = lum(textureSampleLevel(src, samp, posM, 0.0, vec2i(0, -1)).rgb);
  let lumaW = lum(textureSampleLevel(src, samp, posM, 0.0, vec2i(-1, 0)).rgb);
  let rangeMax = max(max(lumaN, lumaW), max(lumaE, max(lumaS, lumaM)));
  let rangeMin = min(min(lumaN, lumaW), min(lumaE, min(lumaS, lumaM)));
  let range = rangeMax - rangeMin;
  if (range < max(FX_EDGE_MIN, rangeMax * FX_EDGE)) { return rgbM; }
  let lumaNW = lum(textureSampleLevel(src, samp, posM, 0.0, vec2i(-1, -1)).rgb);
  let lumaSE = lum(textureSampleLevel(src, samp, posM, 0.0, vec2i(1, 1)).rgb);
  let lumaNE = lum(textureSampleLevel(src, samp, posM, 0.0, vec2i(1, -1)).rgb);
  let lumaSW = lum(textureSampleLevel(src, samp, posM, 0.0, vec2i(-1, 1)).rgb);
  let lumaNS = lumaN + lumaS;
  let lumaWE = lumaW + lumaE;
  let subpixRcpRange = 1.0 / range;
  let subpixNSWE = lumaNS + lumaWE;
  let edgeHorz1 = -2.0 * lumaM + lumaNS;
  let edgeVert1 = -2.0 * lumaM + lumaWE;
  let lumaNESE = lumaNE + lumaSE;
  let lumaNWNE = lumaNW + lumaNE;
  let edgeHorz2 = -2.0 * lumaE + lumaNESE;
  let edgeVert2 = -2.0 * lumaN + lumaNWNE;
  let lumaNWSW = lumaNW + lumaSW;
  let lumaSWSE = lumaSW + lumaSE;
  let edgeHorz4 = abs(edgeHorz1) * 2.0 + abs(edgeHorz2);
  let edgeVert4 = abs(edgeVert1) * 2.0 + abs(edgeVert2);
  let edgeHorz3 = -2.0 * lumaW + lumaNWSW;
  let edgeVert3 = -2.0 * lumaS + lumaSWSE;
  let edgeHorz = abs(edgeHorz3) + edgeHorz4;
  let edgeVert = abs(edgeVert3) + edgeVert4;
  let subpixNWSWNESE = lumaNWSW + lumaNESE;
  let horzSpan = edgeHorz >= edgeVert;
  var lengthSign = select(rcp.x, rcp.y, horzSpan);
  let subpixA = subpixNSWE * 2.0 + subpixNWSWNESE;
  if (!horzSpan) { lumaN = lumaW; lumaS = lumaE; }
  let subpixB = subpixA * (1.0 / 12.0) - lumaM;
  let gradientN = lumaN - lumaM;
  let gradientS = lumaS - lumaM;
  var lumaNN = lumaN + lumaM;
  let lumaSS = lumaS + lumaM;
  let pairN = abs(gradientN) >= abs(gradientS);
  let gradient = max(abs(gradientN), abs(gradientS));
  if (pairN) { lengthSign = -lengthSign; }
  let subpixC = saturate(abs(subpixB) * subpixRcpRange);
  var posB = posM;
  let offNP = select(vec2f(0.0, rcp.y), vec2f(rcp.x, 0.0), horzSpan);
  if (!horzSpan) { posB.x += lengthSign * 0.5; } else { posB.y += lengthSign * 0.5; }
  var posN = posB - offNP;
  var posP = posB + offNP;
  let subpixD = -2.0 * subpixC + 3.0;
  var lumaEndN = L(posN);
  let subpixE = subpixC * subpixC;
  var lumaEndP = L(posP);
  if (!pairN) { lumaNN = lumaSS; }
  let gradientScaled = gradient * 0.25;
  let lumaMM = lumaM - lumaNN * 0.5;
  let subpixF = subpixD * subpixE;
  let lumaMLTZero = lumaMM < 0.0;
  lumaEndN -= lumaNN * 0.5;
  lumaEndP -= lumaNN * 0.5;
  var doneN = abs(lumaEndN) >= gradientScaled;
  var doneP = abs(lumaEndP) >= gradientScaled;
  if (!doneN) { posN -= offNP; }
  if (!doneP) { posP += offNP; }
  // FXAA_QUALITY__PRESET 39: P1..P11 after the first unit step
  var STEPS = array<f32, 11>(1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);
  for (var s = 0; s < 11; s++) {
    if (doneN && doneP) { break; }
    if (!doneN) { lumaEndN = L(posN) - lumaNN * 0.5; }
    if (!doneP) { lumaEndP = L(posP) - lumaNN * 0.5; }
    doneN = abs(lumaEndN) >= gradientScaled;
    doneP = abs(lumaEndP) >= gradientScaled;
    if (!doneN) { posN -= offNP * STEPS[s]; }
    if (!doneP) { posP += offNP * STEPS[s]; }
  }
  var dstN = posM.x - posN.x;
  var dstP = posP.x - posM.x;
  if (!horzSpan) { dstN = posM.y - posN.y; dstP = posP.y - posM.y; }
  let goodSpanN = (lumaEndN < 0.0) != lumaMLTZero;
  let goodSpanP = (lumaEndP < 0.0) != lumaMLTZero;
  let spanLength = dstP + dstN;
  let directionN = dstN < dstP;
  let dst = min(dstN, dstP);
  let goodSpan = select(goodSpanP, goodSpanN, directionN);
  let subpixG = subpixF * subpixF;
  let pixelOffset = dst * (-1.0 / spanLength) + 0.5;
  let subpixH = subpixG * FX_SUBPIX;
  let pixelOffsetSubpix = max(select(0.0, pixelOffset, goodSpan), subpixH);
  if (!horzSpan) { posM.x += pixelOffsetSubpix * lengthSign; } else { posM.y += pixelOffsetSubpix * lengthSign; }
  return textureSampleLevel(src, samp, posM, 0.0).rgb;
}
// Same-size present with FXAA (+ gamma ramp); the raw variant feeds the area resample when the canvas is smaller.
@fragment fn fsFxaa(in: VOut) -> @location(0) vec4f { return ramp(fxaa(in.uv)); }
@fragment fn fsFxaaRaw(in: VOut) -> @location(0) vec4f { return vec4f(fxaa(in.uv), 1.0); }
@fragment fn fsDown(in: VOut) -> @location(0) vec4f {
  // centre from uv (absolute precision), width from the uv derivative: its rounding error is not scaled by the pixel index
  let sd = vec2f(textureDimensions(src));
  let ratio = sd * vec2f(abs(dpdx(in.uv.x)), abs(dpdy(in.uv.y)));
  if (ratio.x <= 1.0001 && ratio.y <= 1.0001) { return ramp(textureSampleLevel(src, samp, in.uv, 0.0).rgb); }
  return ramp(area(in.uv * sd, ratio));
}
`;

// SMAA 1x (Jimenez, Echevarria, Sousa, Gutierrez, "SMAA: Enhanced Subpixel Morphological Antialiasing", 2012): WGSL port of
// SMAA.hlsl (iryoku/smaa 71c806a) preset HIGH, luma edges: edge detection, blending weights (orthogonal + diagonal search,
// corner rounding), neighbourhood blending. Appended to SCREEN_WGSL (src/lut/samp, VOut, vs, ramp); RT metrics come from
// textureDimensions. Checked against the upstream HLSL -> SPIR-V -> MSL build on Metal: <= 1/255 apart on 1080p frames.
// areaTex = the SMAA 1x slice of AreaTex (rows 0..79 of 160x560: subsample indices are 0); searchTex = SearchTex 64x16.
// Copyright (C) 2013 Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro, Diego Gutierrez. MIT license:
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation
// files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy,
// modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software
// is furnished to do so, subject to the following conditions: The above copyright notice and this permission notice shall be
// included in all copies or substantial portions of the Software. As clarification, there is no requirement that the copyright
// notice and permission be included in binary distributions of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY
// OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR
// PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR
// THE USE OR OTHER DEALINGS IN THE SOFTWARE.
const SMAA_WGSL = /* wgsl */`
// areaTex is the SMAA 1x slice of AreaTex (rows 0..79 of 160x560: subsample indices are 0), searchTex the 64x16 SearchTex.
@group(1) @binding(0) var edgesTex: texture_2d<f32>;
@group(1) @binding(1) var areaTex: texture_2d<f32>;
@group(1) @binding(2) var searchTex: texture_2d<f32>;
@group(1) @binding(3) var blendTex: texture_2d<f32>;
const SMAA_THRESHOLD = 0.1;
const SMAA_STEPS = 16.0;
const SMAA_STEPS_DIAG = 8.0;
const SMAA_CORNER = 0.25;
const SMAA_LCA = 2.0;
const AREA_PX = vec2f(1.0 / 160.0, 1.0 / 80.0);
const SEARCH_SIZE = vec2f(66.0, 33.0);
const SEARCH_PACKED = vec2f(64.0, 16.0);

fn smaaLuma(p: vec2i, sd: vec2i) -> f32 { return dot(textureLoad(src, clamp(p, vec2i(0), sd - 1), 0).rgb, vec3f(0.2126, 0.7152, 0.0722)); }
// Pass 1 (rg8unorm): r = edge with the left neighbour, g = edge with the top one.
@fragment fn smaaEdges(in: VOut) -> @location(0) vec4f {
  let sd = vec2i(textureDimensions(src));
  let p = vec2i(in.pos.xy);
  let L = smaaLuma(p, sd);
  let Lleft = smaaLuma(p + vec2i(-1, 0), sd);
  let Ltop = smaaLuma(p + vec2i(0, -1), sd);
  let d = abs(L - vec2f(Lleft, Ltop));
  var edges = step(vec2f(SMAA_THRESHOLD), d);
  if (edges.x + edges.y == 0.0) { return vec4f(0.0); }
  let Lright = smaaLuma(p + vec2i(1, 0), sd);
  let Lbottom = smaaLuma(p + vec2i(0, 1), sd);
  var maxDelta = max(d, abs(L - vec2f(Lright, Lbottom)));
  let Lleftleft = smaaLuma(p + vec2i(-2, 0), sd);
  let Ltoptop = smaaLuma(p + vec2i(0, -2), sd);
  maxDelta = max(maxDelta, abs(vec2f(Lleft, Ltop) - vec2f(Lleftleft, Ltoptop)));
  let finalDelta = max(maxDelta.x, maxDelta.y);
  edges *= step(vec2f(finalDelta), SMAA_LCA * d);
  return vec4f(edges, 0.0, 0.0);
}

fn smaaE(c: vec2f) -> vec2f { return textureSampleLevel(edgesTex, samp, c, 0.0).rg; }
fn smaaDecodeDiag2(e: vec2f) -> vec2f { return round(vec2f(e.x * abs(5.0 * e.x - 3.75), e.y)); }
fn smaaDecodeDiag4(e: vec4f) -> vec4f { return round(vec4f(e.x * abs(5.0 * e.x - 3.75), e.y, e.z * abs(5.0 * e.z - 3.75), e.w)); }
// Diagonal searches: returns (steps, last coverage, end edge rg).
fn smaaSearchDiag1(tc: vec2f, dir: vec2f, M: vec4f) -> vec4f {
  var c = vec4f(tc, -1.0, 1.0);
  var e = vec2f(0.0);
  while (c.z < SMAA_STEPS_DIAG - 1.0 && c.w > 0.9) {
    c = vec4f(fma(vec3f(M.xy, 1.0), vec3f(dir, 1.0), c.xyz), c.w);
    e = smaaE(c.xy);
    c.w = dot(e, vec2f(0.5));
  }
  return vec4f(c.zw, e);
}
fn smaaSearchDiag2(tc: vec2f, dir: vec2f, M: vec4f) -> vec4f {
  var c = vec4f(tc.x + 0.25 * M.x, tc.y, -1.0, 1.0);
  var e = vec2f(0.0);
  while (c.z < SMAA_STEPS_DIAG - 1.0 && c.w > 0.9) {
    c = vec4f(fma(vec3f(M.xy, 1.0), vec3f(dir, 1.0), c.xyz), c.w);
    e = smaaDecodeDiag2(smaaE(c.xy));
    c.w = dot(e, vec2f(0.5));
  }
  return vec4f(c.zw, e);
}
fn smaaAreaDiag(dist: vec2f, e: vec2f) -> vec2f {
  var t = fma(vec2f(20.0), e, dist);
  t = fma(AREA_PX, t, 0.5 * AREA_PX);
  t.x += 0.5;
  return textureSampleLevel(areaTex, samp, t, 0.0).rg;
}
fn smaaDiagWeights(tc: vec2f, e: vec2f, M: vec4f) -> vec2f {
  var w = vec2f(0.0);
  var d = vec4f(0.0);
  if (e.x > 0.0) {
    let r = smaaSearchDiag1(tc, vec2f(-1.0, 1.0), M);
    d.x = r.x + f32(r.w > 0.9); d.z = r.y;
  }
  var r = smaaSearchDiag1(tc, vec2f(1.0, -1.0), M);
  d.y = r.x; d.w = r.y;
  if (d.x + d.y > 2.0) {
    let co = fma(vec4f(-d.x + 0.25, d.x, d.y, -d.y - 0.25), M.xyxy, tc.xyxy);
    let raw = vec4f(textureSampleLevel(edgesTex, samp, co.xy, 0.0, vec2i(-1, 0)).rg, textureSampleLevel(edgesTex, samp, co.zw, 0.0, vec2i(1, 0)).rg);
    let dc = smaaDecodeDiag4(raw);
    let c = vec4f(dc.y, dc.x, dc.w, dc.z);
    var cc = fma(vec2f(2.0), c.xz, c.yw);
    if (d.z >= 0.9) { cc.x = 0.0; }
    if (d.w >= 0.9) { cc.y = 0.0; }
    w += smaaAreaDiag(d.xy, cc);
  }
  r = smaaSearchDiag2(tc, vec2f(-1.0, -1.0), M);
  d.x = r.x; d.z = r.y;
  if (textureSampleLevel(edgesTex, samp, tc, 0.0, vec2i(1, 0)).r > 0.0) {
    r = smaaSearchDiag2(tc, vec2f(1.0, 1.0), M);
    d.y = r.x + f32(r.w > 0.9); d.w = r.y;
  } else { d.y = 0.0; d.w = 0.0; }
  if (d.x + d.y > 2.0) {
    let co = fma(vec4f(-d.x, -d.x, d.y, d.y), M.xyxy, tc.xyxy);
    let gr = textureSampleLevel(edgesTex, samp, co.zw, 0.0, vec2i(1, 0)).gr;
    let c = vec4f(textureSampleLevel(edgesTex, samp, co.xy, 0.0, vec2i(-1, 0)).g, textureSampleLevel(edgesTex, samp, co.xy, 0.0, vec2i(0, -1)).r, gr);
    var cc = fma(vec2f(2.0), c.xz, c.yw);
    if (d.z >= 0.9) { cc.x = 0.0; }
    if (d.w >= 0.9) { cc.y = 0.0; }
    w += smaaAreaDiag(d.xy, cc).yx;
  }
  return w;
}
// How far the last bilinear fetch of a search overshot (SearchTex), then the orthogonal searches.
fn smaaSearchLength(e: vec2f, offset: f32) -> f32 {
  let scale = (SEARCH_SIZE * vec2f(0.5, -1.0) + vec2f(-1.0, 1.0)) / SEARCH_PACKED;
  let bias = (SEARCH_SIZE * vec2f(offset, 1.0) + vec2f(0.5, -0.5)) / SEARCH_PACKED;
  return textureSampleLevel(searchTex, samp, fma(scale, e, bias), 0.0).r;
}
fn smaaSearchXLeft(tc0: vec2f, end: f32, M: vec4f) -> f32 {
  var tc = tc0; var e = vec2f(0.0, 1.0);
  while (tc.x > end && e.y > 0.8281 && e.x == 0.0) { e = smaaE(tc); tc.x -= 2.0 * M.x; }
  return fma(M.x, fma(-(255.0 / 127.0), smaaSearchLength(e, 0.0), 3.25), tc.x);
}
fn smaaSearchXRight(tc0: vec2f, end: f32, M: vec4f) -> f32 {
  var tc = tc0; var e = vec2f(0.0, 1.0);
  while (tc.x < end && e.y > 0.8281 && e.x == 0.0) { e = smaaE(tc); tc.x += 2.0 * M.x; }
  return fma(-M.x, fma(-(255.0 / 127.0), smaaSearchLength(e, 0.5), 3.25), tc.x);
}
fn smaaSearchYUp(tc0: vec2f, end: f32, M: vec4f) -> f32 {
  var tc = tc0; var e = vec2f(1.0, 0.0);
  while (tc.y > end && e.x > 0.8281 && e.y == 0.0) { e = smaaE(tc); tc.y -= 2.0 * M.y; }
  return fma(M.y, fma(-(255.0 / 127.0), smaaSearchLength(e.yx, 0.0), 3.25), tc.y);
}
fn smaaSearchYDown(tc0: vec2f, end: f32, M: vec4f) -> f32 {
  var tc = tc0; var e = vec2f(1.0, 0.0);
  while (tc.y < end && e.x > 0.8281 && e.y == 0.0) { e = smaaE(tc); tc.y += 2.0 * M.y; }
  return fma(-M.y, fma(-(255.0 / 127.0), smaaSearchLength(e.yx, 0.5), 3.25), tc.y);
}
fn smaaArea(dist: vec2f, e1: f32, e2: f32) -> vec2f {
  let t = fma(vec2f(16.0), round(4.0 * vec2f(e1, e2)), dist);
  return textureSampleLevel(areaTex, samp, fma(AREA_PX, t, 0.5 * AREA_PX), 0.0).rg;
}
fn smaaCornerH(w: vec2f, t: vec4f, d: vec2f) -> vec2f {
  let lr = step(d, d.yx);
  let r = (1.0 - SMAA_CORNER) * lr / (lr.x + lr.y);
  var f = vec2f(1.0);
  f.x -= r.x * textureSampleLevel(edgesTex, samp, t.xy, 0.0, vec2i(0, 1)).r;
  f.x -= r.y * textureSampleLevel(edgesTex, samp, t.zw, 0.0, vec2i(1, 1)).r;
  f.y -= r.x * textureSampleLevel(edgesTex, samp, t.xy, 0.0, vec2i(0, -2)).r;
  f.y -= r.y * textureSampleLevel(edgesTex, samp, t.zw, 0.0, vec2i(1, -2)).r;
  return w * saturate(f);
}
fn smaaCornerV(w: vec2f, t: vec4f, d: vec2f) -> vec2f {
  let lr = step(d, d.yx);
  let r = (1.0 - SMAA_CORNER) * lr / (lr.x + lr.y);
  var f = vec2f(1.0);
  f.x -= r.x * textureSampleLevel(edgesTex, samp, t.xy, 0.0, vec2i(1, 0)).g;
  f.x -= r.y * textureSampleLevel(edgesTex, samp, t.zw, 0.0, vec2i(1, 1)).g;
  f.y -= r.x * textureSampleLevel(edgesTex, samp, t.xy, 0.0, vec2i(-2, 0)).g;
  f.y -= r.y * textureSampleLevel(edgesTex, samp, t.zw, 0.0, vec2i(-2, 1)).g;
  return w * saturate(f);
}
// Pass 2 (rgba8unorm): blending weights of the top (rg) and left (ba) edges of this pixel.
@fragment fn smaaWeights(in: VOut) -> @location(0) vec4f {
  let s = vec2f(textureDimensions(edgesTex));
  let M = vec4f(1.0 / s, s);
  let tc = in.pos.xy * M.xy;
  let o0 = fma(M.xyxy, vec4f(-0.25, -0.125, 1.25, -0.125), tc.xyxy);
  let o1 = fma(M.xyxy, vec4f(-0.125, -0.25, -0.125, 1.25), tc.xyxy);
  let o2 = fma(M.xxyy, vec4f(-2.0, 2.0, -2.0, 2.0) * SMAA_STEPS, vec4f(o0.xz, o1.yw));
  var wt = vec4f(0.0);
  var e = smaaE(tc);
  if (e.y > 0.0) {
    let dw = smaaDiagWeights(tc, e, M);
    wt = vec4f(dw, 0.0, 0.0);
    if (dw.x == -dw.y) {
      var c = vec3f(smaaSearchXLeft(o0.xy, o2.x, M), o1.y, 0.0);
      let e1 = smaaE(c.xy).r;
      c.z = smaaSearchXRight(o0.zw, o2.y, M);
      let d = abs(round(fma(M.zz, vec2f(c.x, c.z), -in.pos.xx)));
      let e2 = textureSampleLevel(edgesTex, samp, c.zy, 0.0, vec2i(1, 0)).r;
      c.y = tc.y;
      wt = vec4f(smaaCornerH(smaaArea(sqrt(d), e1, e2), c.xyzy, d), 0.0, 0.0);
    } else { e.x = 0.0; }
  }
  if (e.x > 0.0) {
    var c = vec3f(o0.x, smaaSearchYUp(o1.xy, o2.z, M), 0.0);
    let e1 = smaaE(c.xy).g;
    c.z = smaaSearchYDown(o1.zw, o2.w, M);
    let d = abs(round(fma(M.ww, vec2f(c.y, c.z), -in.pos.yy)));
    let e2 = textureSampleLevel(edgesTex, samp, c.xz, 0.0, vec2i(0, 1)).g;
    c.x = tc.x;
    let w = smaaCornerV(smaaArea(sqrt(d), e1, e2), c.xyxz, d);
    wt = vec4f(wt.xy, w);
  }
  return wt;
}
// Pass 3: neighbourhood blending of the frame (src) with the weights, then the gamma ramp.
fn smaaBlend(pos: vec2f) -> vec3f {
  let s = vec2f(textureDimensions(src));
  let rcp = 1.0 / s;
  let tc = pos * rcp;
  let bl = textureSampleLevel(blendTex, samp, tc, 0.0);
  let a = vec4f(textureSampleLevel(blendTex, samp, tc + vec2f(rcp.x, 0.0), 0.0).a, textureSampleLevel(blendTex, samp, tc + vec2f(0.0, rcp.y), 0.0).g, bl.z, bl.x);
  if (dot(a, vec4f(1.0)) < 1e-5) { return textureSampleLevel(src, samp, tc, 0.0).rgb; }
  let h = max(a.x, a.z) > max(a.y, a.w);
  let off = select(vec4f(0.0, a.y, 0.0, a.w), vec4f(a.x, 0.0, a.z, 0.0), h);
  var bw = select(a.yw, a.xz, h);
  bw /= bw.x + bw.y;
  let bc = fma(off, vec4f(rcp, -rcp), tc.xyxy);
  return bw.x * textureSampleLevel(src, samp, bc.xy, 0.0).rgb + bw.y * textureSampleLevel(src, samp, bc.zw, 0.0).rgb;
}
@fragment fn smaaFinal(in: VOut) -> @location(0) vec4f { return ramp(smaaBlend(in.pos.xy)); }
@fragment fn smaaFinalRaw(in: VOut) -> @location(0) vec4f { return vec4f(smaaBlend(in.pos.xy), 1.0); }
`;
// SMAA lookup tables, zlib + base64 (upstream Textures/AreaTex.h rows 0..79 as RG8 160x80, Textures/SearchTex.h R8 64x16).
const SMAA_AREA_Z = 'eNrVnIdXIskWh6ubbmIDgkgQEUwgYsA8g6NAExUQA+acdQyjk9PuO++9f/zdqkYGHMcuBH0ufXZn99RUXe/n796qrroUQjIfN6rpU2N3FJmMTorkH7HsT/G3/4//iG6JhWhezIjTYjqaEpNiAp44eWLRmFh8uH+1TwYmg5PDk6OT45OvJl/DE4JngjxvSk/kX3R2ZR0II20t/tfYHUUp+e17cj3pYHw4Phofi42Lr2KvxddiCJ4J/EQnxDfSg7aEaWvMFW2PeMP+cG+4f2pganBqaGoYnpGpUXjGpsbhobUr68AxIFA83v8au1Pzu9StWPOumfa0N+VPBuJ98YF4MD4YH4oNx0ZiI+JobEwcE8fFcXSqLOgzlpQj7op5oh1Rb8QX8YcDQLIv3B8eCAfDQcKzbvzeo03Uh5jH+l9jdyRS+vFeuaNftuQdOdeMZ7oj1ZX0Jf2JnkQvkOyPD8SCmGYMaKJLbkMzb8g2pm3JZmDoFtvFzmhX1BfpjvgjPSWSYr34fUVvURq1P9b/GrtT6++T4lCzbig0zttmm7Ouafd0expT9Ca7E8AxHohLJPvRNburWtbNGbPmaWvKnnQmXHF3rK1IEatR4lg3/X1HN2gNhZDzcf7X2J2a3xf2VLmjWzUWzPNNeXvWmXHNuKfb0kWKCV+iyBG9Zw/5DXVBmDPmzDOWtC3lkBjGPWKJIqixbvx+ok/oAM2gILI+xv8au1Pz+8qe8/vqDWEFE7TM2nIOwrB12pMGisnOJNaiL+FDH5ljblu1ol3U5xty5oxl2pq2J5sTmGFr3EOU2AEU68gPh+AyTAPdqPEx/GrqTs3vG3PJHam2tev6ZUIwb521Z5szEkN3WlJiR7ILfWLOFHvKdfWybqFIcMZKVNicaCEM3YRi3fj9hb6hK7SNMmgcdaCGav2vsTuKVvy8f/bjO/NOcaLcVW/p1vTLDYumectcE1EhYZgGhpIS0WfmXHHAb6lWNQVhwQAETdnGmaZpW9pOIvmWIa1dCgDfYRI9RAUkQhC6kaFafjV1p+b3g7lhz/gD1Y5mQ1g1LAHBhUYgiFUIDGdaMq5pwhB9QRfsEbcDClzRFoT5XwQhjnEkSwwTdeP3N/qBPqIztAESmkABmAj01fhfY3d6fjAxnHOHyj31lnZdWC4RhDi25eyZZngwQxfwu2KPuT1+U7WmWdYt6ueN+YZZIAhx3JQuqhAY1pHfT/QZXaI9tIjiaBT5kAMJ1fCrqTs1v5/oA3uhOAYFbms2davCyi1BSx7iOEtUiBkCv3fsKUTwNlHgEhCcKyNYVKEjWVd+YBMdwTIki6YgCDtgKtVVw6+G7lXw+8heKU75Q5wDteu6VX1Jg5AJcziOCUOYzq5hBjnkdpWSAiEL/iIIcVxUYR35/QU2b9ApTAILKIFeo17kQU20r7U1dqfm9xdMrO/YM+5IuY9zoG5dKCPYCBrEswkwxD8M81aBI3gLFLiqwQpcMMwZZwnBLCEIKqwrv2/oAzpH+2gFJBRBI8iPWmExoqHlV0P3Kvh9Zq7Zt4oT/gArEAiuCSv6pSLBPM6EZDaBH+aGuYAMuM/vEAVKMTyPCZokgjiOZ+rK7zssgq8gBDfQPErCNBBEXpgIzEiNnrp7VfxuIAPiCN7DORBieA1nQcOSacE0b56XMmET8HvPXOIMCBG8pdoABeIYLiNoJgSp+blhaXsMS4yv4OZPeP6C5++y5y+0iq4hhX2DifS+drn9P5nx5drp+X1h3rOXijPuWAmrGDWeRSCGMUFjwTRvWiAE5zC/D8DvTHEEEbxdUmBBj2fiMoJV6E8LHmzCS8INyOQrjP+9jBSmF0dL6AQE9P7edvn9vwfHl2un5/cV+F2RCIY5BHLgphZnwRW8ljFCDEsEGwm/K+AnRfCtAkkWhHlEIpgzZ6uKXwXqQ2mYIA/AC8zpIyw5vhR9uQZ6Hpg459D6ve00+38PjC/XTvse9Tfw+wD8ziGCjyCCd8g6hsQwzCMF0KBEEMb8CCsYPIMc8LugwA1QIJ5FloQKglW+vzGoHYXgNX8ZpslDWO5ewpLjBtL+J/DjBOjp4fX1/na6/b8/ji/XXgU/9BFmYMiA3BG/jwlqNvE8jNeCeB4pEiT8rplz9gTWMHslBZIYLmZBQvAR779OSOxheE0oQKLfg3R/CpPmFXl9nQN6zB/a6ff/7u0v1962JZwqL7kb9j37kfnEfGa+oC9Em1idv57vYsS2JOyqj/m33KXiHXvDfmA+MHd74OcH3UNrt8JZK3AahxfVDLwsrIES9sELeDGCyMUbeMy97dXs/93TX649MG1d1G9odlWH/Al3pjhXXECQvmOvmRt43jOEEijq04q1r9c5YU7oc7pF9Ypqg9/m97gD7khxwp6yZ+w5e8FcMlfMO1p+tHbvuNsIrwdBWGLEYam2AAu2jTsbeL+3V7f/91t/ufbBmCtjmTcs6zbU26o95QF/xJ1wp4ozxVvw6BIeyavrPWHC2d3tGrKGTFFDSsho85pF1ZJylV/nN/ltbpcDmopD9piWH63d3xxugBVNAF5Up+BlIQsLtrsbeHfbq93/u9Nfrn042p50ZBvnjAVhRbuu3lLtKPf4A/6QO4YH+4M9AnWdqBLmIZfX29pvH7GETGFjXEjpMtqcZl61ABxXeEKS26LlR2v3HpcNEEw+UMFreFlI3rOBV9le/f5fRX+59tGIL+5K27LmOeOiflm3qllXb6q2lbvgzT4P8Un8OVGcnvM5/YS1v7Wryx1oHrSONYYapoyiPiGktDParCavwhwLymVafrR273VajxzgTC+8ak3cu4FX3v6Y/b+y/nLt42F/rC3ZPG3NmecaFvRYDWvEly3lTsmbQ+7oilvURk0j9oC7s9Ptd/bbhpvGzaGGSWNEHxMSQppQnFXlafnR2v2D2wKkIw+8qAb/sIH3q/1x+3+l/nLtr8K90Y64K+WYseTM+YYFQ0FY1pV8AUXguAJvrhWr6pQhZBls9gNBT3dLn2PQOmKRGIYNohAXkjrQIi0/Wrt/dFyHmuA13/vHDbzb9sfu/xX7y7W/DvdHvTFP0pm2ZYgn84ZF/ZIOR9SaZkO9UfRl94bdUGWFsGnM2u/0ezo7PN2ugGPANmQdNWOGb4BhVBCFBC0/WrsPuK6FhO58YANPan/8/h/pL9f+emog0i22J0AJ01bwxASeQEYqCEughltfIDN9YLf5vDZuDDUO2/tafJ6ODo/P1dPcZw9ahy2j5leE4ZQxSs2P0u6DzmuQ+cENPNxey/4f9JdrD00NRvxiR9wNSrDPNGUbsSdzxgW9pIaSLx+ZfX5RnRKmTONNg46AixD0unqcvY4BK0RyI2Y4YZyg5UdrV8Z9tcwGnrrG/T+1XHtoaigciHbF2hKuZHPahj2ZlTwxSGrAEQW+fGIOuWVVRicaQ+YR64Cjx+UFgm1el98ZcPSDCoeaRs3AkJ4fnd3/9/6fXPvE1DBkcp/YHncnWiCWyjyZL3pCIuozc8ytKnPahH6qYdwyZOtrBoJt7e1AsLsl4Oh1BK0kkmn50dpFL/yD/eiDTNQZ9xAl2HE2wp7MYk8gI+F4AjV8YU4U6/y8Ji1EQIGj1qC91+m/JehzBZpBhbagdbAafjR2Xz6/kXB/xI8jKd6KlYCzUdETE94rwRkJ1PCFOWW3+AXVjDamn2x4ZR6GGA44u4sEWyETAkGYTej50dl96fzeTI2GByI9US9EElYCZHOcjTKNlZ4sfkFv2W1uSZXVJiQFWgat/Y5Ai8/lbW9rb+tqlTJhgJYfrd1/Ar9gOBDxiZ2SEqRYwtnolyeQkb6ic3aXW1HmIYJFwxtQ4AjEcB/MxN7WrluCkAmr4Udj9+XzGwM/eiPd0S6Sy0EJUizd8eQrumT3uFV+HiI4LoSJAoesQUcAz8S/CPro+dHZffn8xqcGIZP7IZI6IJKKSsCxNAPZKGsueoL5HXDr/CJEcFKIGt8YX+FZBMdws79E0O2l50dn95/AbwgyeU9UiiRJCcVYwvk8J3nyFV0xR4pNvqCa1aR1MWHKOGEeg1kkaOuT5hGJYGc1/Gjs/hP4DYf7IRNJkSQpwZnGsWSV8jnx5Bt6xxyzW9yyMg8RnAAFTmAFwiwStAekecTdCQSr4Udj96Xz20cX5EDuS/G44UfF4enP0kHxv9F/0H/h3/8lz3+Kf94+/y79lxrF0TLaQyfk8OaaHFLhbfjP5Mjv10FJHB2A5RtygPa75Z+lQ+qX/snqVpQ7igP2lD0nBxg3QPOXx5+L3n4DYnT8UMRm6xUmVAk+xy0qVthNdpvZYw6YY+aEOUVnQPUCXQLZqCenW1VuKw6J5QvmXYXlTyXOL/2TasrrlzVryh1+nxwGkaMg9gr8wUc514zk08ciMwp+S0Kv0+kzD+lDuqg6pcryeX6RW+ZWFevsFrvN7rKY5iET7UlZ8/qCZoNYPrxjGduWLL/0T8I1Y5kzFHRr6k3VjnKXP8QUFafsW+INORQj/lDz21VPmLtdLq+13zRiCAlhbRwoZpQ5fp5f4Ja4FW6VW1dssmIw4cpY8oYlYnlbuVdh+Vw6QAK7L51fvD3tyJWOcTZLxzjElxLHS5aa3zGf0A9Zva2tXfaAZdA0ZgwJUzpRm9CkVDOqrDKPOfIFLjqMLWcb54nltbIDJGz5RHFWtPzS+cW8KdeMLWcGP8gxzgbxZFe5X+bLKXhTyekBfm+5nC5k6rd3ud2dzX5rf+OwadwY0k8KEW0MKKYxRdWsMjqKLU/bZollUGGF5YOS5RfPz5/wTDdnmvJFP1a16yVP8CHOIX8EvhwrqPldKhbUUcOIJdDcCQSd3ba+pkHzSEORISgxrk2CFqNjMX/Sk27OEsvkCK7M8m7J8ovnF0h0pF3T9pwF/GhYNCwJK7o18GQTe4JjSlIiT83vHbuiSgkh06DV7+z0eDpauh0B64BlyDza8MoYMrwRwkIUKEbHsWXQ/r2Wt1W7Rcty5X9u98Pt8ueXD5cPyo0f64t3Jd1pZ8aWs8yV/FjVgRbAE8iHkidKan437Aaf0YaNY439dn9LBxB0+Rw9tj5r0DxMGE4Awykh+gpbTrinieW8qdIyLkqQLMuV/6GwVvtgu8xHtnxQZnxxIO5LtoMOHFnrbGPetID90C8Lq0QLwFC1TXRYye0Bfh+YbT6vjguhhuGmPke3ixD0NvfYe0GFEMnmUSMwNEZfY8uJ9jSxDL+7Cstrms2iZbnyP1zAp1A80C7zkS0flBlfDMb9iY4k1oE92wQzcckPiCac1YueVMFvj1tQpXRTxnHzoDXg8BUJOv0Qx/3WYCNEsnkM8wPL8Y5U0fJsheUVSf9gWa78TyrgY5j2x5X/yZcPyowvDsV7El3JNtBBc8ZW7gdEE3iyLqlQQ83vI3PILSlntKI+1DBiGbD1NHtdHW1t7UAQMiGoMNiEIzkawpbjJcu5CstYhZJlufK/XwV8jyr/ky8flBlfHIr1xr0QR1gHOIab8rd+GLAfWIXYE2p+n5gjxSqf0yQErMAha5+9x+l1tROCLT5HQFKhBfPDlpPE8swdywXyu8OW5cr/ygv4HlH+J18+KDO+OAx5vBtmQg/WwYwd/LCU+aFfkXK6jprfZ+aEXefnVCltBBQ4ag5aex3+EkGcCR0BmE2iE+WWYQVVYbkAKpQsy5X/VRbwVV3+J18+KDO+OBLrhwyI46iV6ABHkmUO+2FaMBbzEXhCze8LOmU3pYMmYRIUOGwZgCzY3YIJtre1dgFByIR24FdmOY21X2YZ1qJFy3Llf3cL+Kos/5MvH5QZH7wYgDwEcZRyF3Vgm8W56I4fVfA7wwdNyixEcNiAFTho7bfjecTbeksQMiHhNxDrSRQtz1RYnoffnWRZrvzv9wK+qsr/5MsHZcYXR2PBeABWEp1EBy0ZKZKwH+aSH5AJK3k9yI8cNPF5VVorCnibf8SCYzjg8Lq6SgRbgB9YjhUtp1qn71heKFqWK/+7r4CvivI/+fJBmfHFMeDXC3moC2dyokBH1g6RhLN5mR9V8LuoPGgCBQ5ZgxDDeCYuEQR+YDlWtAyrmArL8EZStCxX/nd/AR91+Z98+aDM+OKYOAh53A9xBJm8pAOSi8r9oI7fr+iS2VesQwbMapK6KFEgnkX6bQEyj0gE3dE35ZbhTbjCMtagZFmu/O9PBXyU5X/y5YMy44vjsI7ogzWgD1bRbb90QCIJz4dFP6j1hw+aDtkNrqCchTlYxAdNxlGYRYLWPoc0j3S5gSDwq7CcrrCcw/MIsSxX/vfnAj6q8j/58kGZ8Wnvv9qjvL+Jm6S8/6oO90eQ8r4HCvQoyv/kywdlxqf9HtAF7f1Nz3r/lVqmgE9Nxe/B8kGZ8aP1vr/pue+/eurv/8r8BbHe9zc98/1Xte7/yX2/V65/3e9veu77r2rc/5P7fm+9+FHf3/Tc91/VuP8n9/3eevGjvr/pue+/qnH/T+77vfXiR31/03Pff1Xj/p/c93vl+VVzf9O+/P1Nz33/VY37f3Lf760bP/r7m573/qu67v9VP8AT3N/0vPdf1Xn/r9oB6n5/03Pff1X3/b/qBniC+5ue9/6rJ9j/q2aAut/f9Pz3Xz3B/h/9AE9wf9Nz33/1JPt/tAM8wf1N9b3/6tEbeLXu/9EN8CT3N9X3/qtHb+DVuv9HMwCtH5X3N+0/dH9T/e+/evQGXq37f/IDPMn9TfW//+r/t/9XN34ABmbgC8UZXkXfKhBmkWIMFwnW+/6r/wGhdZL3';
const SMAA_SEARCH_Z = 'eNr794+hvp6B4R+EggIgE8QDU//qYUJYwT8K9VMK/g1x91MKkJ2KVbAev/sp1T/S3T/UAQCDOFlN';
const inflateB64 = async b64 => new Uint8Array(await new Response(new Blob([Uint8Array.from(atob(b64), c => c.charCodeAt(0))]).stream()
  .pipeThrough(new DecompressionStream('deflate'))).arrayBuffer());

// The renderer the page holds. A lost device (driver reset, sleep, GPU process crash) is replaced under it: the game waits on
// its next packet, the old pump ends, a new device opens on a new canvas (opts.newCanvas: the old one no longer reaches the
// screen) and drains the packets made for the old one, and the host sends every live object again (GPU_RESTORE, host/d3d9.c
// device_restore). The retry is for Chrome's own block: after a second GPU reset requestAdapter() answers null at once for
// up to about 2 minutes (gone with --disable-domain-blocking-for-3d-apis), and the game stays paused meanwhile.
// Ephemeral OPFS cold backing store for single-owner D3DPOOL_MANAGED textures and buffers (survives device.lost).
// Uses FileSystemSyncAccessHandle in the GPU worker (zero JS-heap retention, no fsync stalls; OS page cache absorbs writes).
async function openOwnStore(report) {
  if (typeof WorkerGlobalScope === 'undefined' || !(self instanceof WorkerGlobalScope)) return null;
  if (typeof navigator === 'undefined' || !navigator.storage?.getDirectory) return null;
  let ah = null, kept = [], logRoom = null;
  try {
    const dir = await navigator.storage.getDirectory();
    const fh = await dir.getFileHandle(rnOwnName('mafia2-own-backing.bin'), { create: true });
    if (typeof fh.createSyncAccessHandle !== 'function') return null;
    kept = await ownKept(dir);
    if (!kept.length) logRoom = await epochRoom(dir);
    // With commits to go back to, the tab that just died may hold the file for a moment more.
    for (const t = performance.now(); !ah;) try { ah = await fh.createSyncAccessHandle(); }
      catch (e) { if (!kept.length || performance.now() - t > 5000) throw e; await new Promise(f => setTimeout(f, 50)); }
  } catch (e) {
    report?.('gpu.js: OPFS ownStore unavailable: ' + (e?.message || e));
    return null;
  }
  const texMap = new Map();             // id -> Map<subKey, { off, cap, len, w, h, bpr }>
  const bufMap = new Map();             // id -> { off, cap, len }
  const freeList = new Map();           // cap -> [off, ...]
  let eof = 0, liveBytes = 0, reads = 0, restores = 0, writeErrs = 0, failed = false;
  let scratch = new Uint8Array(65536);  // non-SAB view for SyncAccessHandle.read/write
  const ensureScratch = n => {
    if (n > scratch.byteLength) scratch = new Uint8Array(Math.max(n, Math.min(scratch.byteLength * 2, 16 << 20)));
    return scratch.subarray(0, n);
  };
  const bucket = n => {
    if (n <= 4096) return 4096;
    if (n <= (1 << 20)) return 1 << (32 - Math.clz32(n - 1));
    return (n + 65535) & ~65535;
  };
  const allocSlot = len => {
    const cap = bucket(len), fl = freeList.get(cap);
    if (fl && fl.length) return { off: fl.pop(), cap };
    const off = eof; eof += cap;
    return { off, cap };
  };
  const reuse = (off, cap) => { let fl = freeList.get(cap); if (!fl) freeList.set(cap, fl = []); fl.push(off); };
  // Commits of the epoch log refer to slots of this file: a pinned slot is never written again, and is free once nothing names it.
  const marks = new Map();              // mark -> its index, words {id, layer << 8 | level (~0: a buffer), off / 4096, len, w, h, bpr}
  const pins = new Map(), dead = new Set();   // off -> how many marks name it | pinned, and gone from the live index
  const freeSlot = e => {
    liveBytes -= e.len;
    if (pins.has(e.off)) dead.add(e.off); else { dropLate(e.off); reuse(e.off, e.cap); }
  };
  const pin = (mark, map) => { marks.set(mark, map); for (let i = 0; i < map.length; i += 7) { const off = map[i + 2] * 4096; pins.set(off, (pins.get(off) || 0) + 1); } };
  const early = new Set();             // given back before its command came by
  const unpin = mark => {
    const map = marks.get(mark); if (!map) { early.add(mark); return; }
    marks.delete(mark);
    for (let i = 0; i < map.length; i += 7) {
      const off = map[i + 2] * 4096, n = pins.get(off) - 1;
      if (n) pins.set(off, n); else { pins.delete(off); if (dead.delete(off)) reuse(off, bucket(map[i + 3])); }
    }
  };
  // Another file of this page may ask for more room than there is (web/epoch_worker.js claims its own): a write of that moment is refused too,
  // and one refusal turned the store off for good. So it is tried again before that counts.
  const nap = new Int32Array(new SharedArrayBuffer(4));
  const put = (buf, o) => { for (let k = 0; ; k++) try { return ah.write(buf, o); } catch (e) { if (e.name !== 'QuotaExceededError' || k === 3) throw e; Atomics.wait(nap, 0, 0, 60); } };
  // Written behind the picture: this thread also draws, and a texture written where its command stood cost up to 200 ms of one frame on a
  // slow computer. The bytes wait in memory and go out in pieces while the game has nothing to draw (drain, from pump). A slot that is read
  // or named by a commit is written first. Bytes the disk refuses stay here and go on answering reads.
  const late = new Map();              // off -> {v, done}, oldest first
  let lateBytes = 0;
  const LATE_MAX = 48 << 20, PIECE = 128 << 10;
  const writeLate = (off, q, max) => {
    const n = Math.min(max, q.v.byteLength - q.done);
    try { if (put(q.v.subarray(q.done, q.done + n), { at: off + q.done }) !== n) throw 0; }
    catch {
      writeErrs++;
      if (!failed) { failed = true; store.onFail?.(); }      // a full disk: the host stops dropping copies and takes back what it dropped (own_sweep)
      return false;
    }
    if ((q.done += n) === q.v.byteLength) { late.delete(off); lateBytes -= q.v.byteLength; }
    return true;
  };
  const flushLate = () => { for (const [off, q] of late) { if (failed) return; writeLate(off, q, Infinity); } };
  const dropLate = off => { const q = late.get(off); if (q) { late.delete(off); lateBytes -= q.v.byteLength; } };
  const writeBytes = (off, u8, srcOff, len) => {
    dropLate(off);
    late.set(off, { v: u8.slice(srcOff, srcOff + len), done: 0 }); lateBytes += len;
    for (const [o, q] of late) { if (lateBytes <= LATE_MAX || failed) break; writeLate(o, q, Infinity); }
    return true;
  };
  // A write that did not happen leaves no entry: an older one would answer a later read with bytes the game replaced.
  const forget = (map, key) => { const e = map?.get(key); if (e) { freeSlot(e); map.delete(key); } return false; };
  const slotOf = (off, len) => { for (const [o, q] of late) if (off >= o && off + len <= o + q.v.byteLength) return q.v.subarray(off - o, off - o + len); return null; };
  const readBytes = (off, len) => {
    const q = late.size ? slotOf(off, len) : null;
    if (q) return q;
    const v = ensureScratch(len);
    try { return ah.read(v, { at: off }) === len ? v : null; }
    catch { return null; }
  };
  const store = {
    onFail: null,
    get failed() { return failed; },
    // One piece of what waits, in a turn with nothing to draw. False: nothing waits.
    drain() { if (failed || !late.size) return false; const [off, q] = late.entries().next().value; return writeLate(off, q, PIECE); },
    putTex(id, level, layer, w, h, bpr, u8, srcOff, len) {
      let m = texMap.get(id);
      if (failed || !len) return forget(m, (layer << 8) | level);
      if (!m) texMap.set(id, m = new Map());
      const sk = (layer << 8) | level, prev = m.get(sk), cap = bucket(len);
      let off;
      if (prev && prev.cap === cap && !pins.has(prev.off)) { liveBytes += len - prev.len; off = prev.off; }
      else { if (prev) freeSlot(prev); const s = allocSlot(len); off = s.off; liveBytes += len; }
      m.set(sk, { off, cap, len, w, h, bpr });
      if (!writeBytes(off, u8, srcOff, len)) return forget(m, sk);
      return true;
    },
    putBuf(id, len, u8, srcOff) {
      if (failed || !len) return forget(bufMap, id);
      const prev = bufMap.get(id), cap = bucket(len);
      let off;
      if (prev && prev.cap === cap && !pins.has(prev.off)) { liveBytes += len - prev.len; off = prev.off; }
      else { if (prev) freeSlot(prev); const s = allocSlot(len); off = s.off; liveBytes += len; }
      bufMap.set(id, { off, cap, len });
      if (!writeBytes(off, u8, srcOff, len)) return forget(bufMap, id);
      return true;
    },
    readTex(id, level, layer, th, pitch, dstU8, dstOff) {
      const m = texMap.get(id), e = m?.get((layer << 8) | level);
      if (!e) return false;
      const src = readBytes(e.off, e.len);
      if (!src) return false;
      reads++;
      if (e.bpr === pitch) dstU8.set(src, dstOff);
      else {
        const rows = Math.floor(e.len / e.bpr);
        for (let r = 0; r < rows; r++) dstU8.set(src.subarray(r * e.bpr, r * e.bpr + e.bpr), dstOff + r * pitch);
      }
      return true;
    },
    readBuf(id, byteOff, len, dstU8, dstOff) {
      const e = bufMap.get(id);
      if (!e || byteOff >= e.len) return false;
      const n = Math.min(len, e.len - byteOff);
      const src = readBytes(e.off + byteOff, n);
      if (!src) return false;
      reads++;
      dstU8.set(src, dstOff);
      if (n < len) dstU8.fill(0, dstOff + n, dstOff + len);
      return true;
    },
    restoreTex(id, level, layer, cb) {
      const e = texMap.get(id)?.get((layer << 8) | level);
      if (!e) return false;
      const src = readBytes(e.off, e.len);
      if (!src) return false;
      restores++;
      cb(src, e.w, e.h, e.bpr, e.len);
      return true;
    },
    restoreBuf(id, cb) {
      const e = bufMap.get(id);
      if (!e) return false;
      const src = readBytes(e.off, e.len);
      if (!src) return false;
      restores++;
      cb(src, e.len);
      return true;
    },
    freeId(id) {
      const m = texMap.get(id);
      if (m) { for (const e of m.values()) freeSlot(e); texMap.delete(id); }
      const b = bufMap.get(id);
      if (b) { freeSlot(b); bufMap.delete(id); }
    },
    clear() {
      if (!marks.size) {
        late.clear(); lateBytes = 0;
        texMap.clear(); bufMap.clear(); freeList.clear();
        eof = 0; liveBytes = 0;
        try { ah.truncate(0); } catch {}
        return;
      }
      for (const m of texMap.values()) for (const e of m.values()) freeSlot(e);
      for (const e of bufMap.values()) freeSlot(e);
      texMap.clear(); bufMap.clear();
    },
    // The index as of now, for a commit of the epoch log; it answers to web/epoch_worker.js, which writes it into the commit.
    mark(id) {
      if (early.delete(id)) return;
      flushLate();                       // the commit must find every byte it names in the file
      const w = [];
      for (const [k, m] of texMap) for (const [sk, e] of m) w.push(k, sk, e.off / 4096, e.len, e.w, e.h, e.bpr);
      for (const [k, e] of bufMap) w.push(k, 0xffffffff, e.off / 4096, e.len, 0, 0, 0);
      const map = Uint32Array.from(w);
      if (failed || marks.has(id)) { bc?.postMessage({ own: 'map', mark: id, map: null }); return; }
      pin(id, map);
      bc?.postMessage({ own: 'map', mark: id, map });
    },
    // A process restored from that commit: its index is the live one again.
    adopt(id) {
      const map = marks.get(id); if (!map) return false;
      store.clear();
      for (let i = 0; i < map.length; i += 7) {
        const [k, sk, page, len, w, h, bpr] = map.subarray(i, i + 7), e = { off: page * 4096, cap: bucket(len), len };
        dead.delete(e.off); liveBytes += len;
        if (sk === 0xffffffff) bufMap.set(k, e);
        else { let m = texMap.get(k); if (!m) texMap.set(k, m = new Map()); m.set(sk, { ...e, w, h, bpr }); }
      }
      return true;
    },
    stats() {
      let texLevels = 0; for (const m of texMap.values()) texLevels += m.size;
      return { texLevels, bufs: bufMap.size, liveMB: +(liveBytes / 1048576).toFixed(1), fileMB: +(eof / 1048576).toFixed(1), reads, restores, writeErrs, late: late.size, marks: marks.size, pinned: pins.size, dead: dead.size };
    },
  };
  // What the kept commits name stays; the rest of the file is free room.
  for (const c of kept) { pin(c.mark, c.map); for (let i = 0; i < c.map.length; i += 7) dead.add(c.map[i + 2] * 4096); }
  const slots = new Map(); for (const c of kept) for (let i = 0; i < c.map.length; i += 7) slots.set(c.map[i + 2] * 4096, bucket(c.map[i + 3]));
  for (const [off, cap] of [...slots].sort((a, b) => a[0] - b[0])) {
    while (eof < off) { const g = off - eof, piece = g >= 1 << 20 ? 1 << 20 : 1 << (31 - Math.clz32(g)); reuse(eof, piece); eof += piece; }
    eof = off + cap;
  }
  try { ah.truncate(eof); } catch {}
  const bc = typeof BroadcastChannel === 'function' ? new BroadcastChannel(rnOwnName('rn-epoch')) : null;
  if (bc) bc.onmessage = ({ data: d }) => {
    if (d.own === 'room?') bc.postMessage({ own: 'room', ok: logRoom });
    else if (d.own === 'free') unpin(d.mark);
    else if (d.own === 'only') for (const m of [...marks.keys()]) if (!d.marks.includes(m)) unpin(m);
  };
  return store;
}
// Is there room for the epoch log beside this store? Asked before the store writes anything: a private window refuses the log's claim, and a
// refusal in the middle of play made it refuse the store's own next write too, in one start of three. null: not known, the log finds out.
async function epochRoom(dir) {
  let h = null, d;
  try {
    d = await dir.getDirectoryHandle(rnOwnName('snap'), { create: true });
    h = await (await d.getFileHandle('epoch.pages', { create: true })).createSyncAccessHandle();
    h.truncate(EPOCH_ROOM + EPOCH_SPARE); h.truncate(EPOCH_ROOM); return true;
  } catch (e) {
    if (!h || e.name !== 'QuotaExceededError') return null;
    try { h.truncate(0); } catch {}
    return false;
  } finally { try { h?.close(); } catch {} }
}
// The store's index in each commit of the epoch log on disk (web/epoch_read.js): [{mark, map}].
async function ownKept(dir) {
  if (typeof readCommit !== 'function') return [];
  let f; try { f = await (await (await dir.getDirectoryHandle(rnOwnName('snap'))).getFileHandle('epoch.meta')).getFile(); } catch { return []; }
  const out = [];
  for (let at = 0; at < 4 && at * META < f.size; at++) {
    const w = new Uint32Array(await f.slice(at * META, at * META + W * 4).arrayBuffer()); if (w.length < W || w[0] !== MAGIC || w[14] > META) continue;
    const b = new Uint8Array(await f.slice(at * META, at * META + w[14]).arrayBuffer());
    const c = readCommit({ read: (d, { at: o }) => { const s = b.subarray(o, o + d.byteLength); new Uint8Array(d.buffer, d.byteOffset, d.byteLength).set(s); return s.length; } }, 0);
    if (c?.mark) out.push({ mark: c.mark, map: c.own });
  }
  return out;
}
async function startGpu(M, canvas, report, onFirst, opts = {}) {
  let cur = null, size = null, scene = '', replacing = false, stopped = false, firstDone = false;
  const ownStore = opts.ownStore !== undefined ? opts.ownStore : await openOwnStore(report);
  const ownTexBc = new Map();
  const fireFirst = () => { if (!firstDone) { firstDone = true; onFirst?.(); } };
  const settle = state => { try { opts.onSettle?.({ state, pending: 0, lost: true }); } catch {} };
  const open = (first, o) => {
    let me;
    return openGpu(M, canvas, report, first, {
      ...opts, ownStore, ownTexBc, ...o,
      onLost: () => { if (!stopped && me && me === cur) replace(); },
    }).then(g => (me = g));
  };
  async function replace() {
    if (replacing || stopped) return;
    replacing = true;
    try {
      while (!stopped && cur && cur.lost()) {
        const old = cur, t0 = performance.now();
        settle('loading');
        await old.ended;                       // the host wakes one waiter per packet (gpu.c gpu_submit): never two pumps parked on seq
        old.stop();
        if (stopped) return;
        let replaced = false;
        for (let why = ''; !stopped;) {
          try {
            await gpuAdapter(opts.compat);
            if (stopped) return;
            if (opts.newCanvas) canvas = await opts.newCanvas();
            if (stopped) return;
            const g = await open(() => { fireFirst(); settle('ready'); report(`webgpu: first frame on the new device after ${(performance.now() - t0).toFixed(0)} ms`); }, { restore: true });
            if (stopped) { g.stop(); return; }
            if (size) g.setCanvasSize(...size);
            if (scene) g.setScene(scene);
            cur = g;
            replaced = true;
            break;
          } catch (e) { why = e?.message || String(e); }
          if (performance.now() - t0 > 150000) { stopped = true; report('STOP graphics device lost and not replaced: ' + why); return; }
          await new Promise(f => setTimeout(f, opts.retryMs ?? 250));
        }
        if (!replaced) return;
      }
    } finally {
      replacing = false;
      if (!stopped && cur && cur.lost()) replace();
    }
  }
  cur = await open(fireFirst);
  if (cur.lost()) replace();
  return new Proxy({
    setCanvasSize(w, h) { size = [w, h]; cur.setCanvasSize(w, h); },
    setScene(name) { scene = name; return cur.setScene(name); },
    stop() { stopped = true; cur?.stop(); },
  }, { get: (t, k) => t[k] || (k === 'then' ? undefined : cur[k]) });
}

// WebKit's GPU process (Playwright WebKit 2388, Safari engine) keeps the whole WGSL AST of every shader module it ever built, ~150-215 KB
// per module, even after the JS wrapper is collected, so every module rebuilt after an LRU eviction adds another AST (2026-12-18).
const IS_WEBKIT = typeof navigator !== 'undefined' && /AppleWebKit/.test(navigator.userAgent) && !/Chrome|Chromium/.test(navigator.userAgent);
// GPU object accounting (cheap counters): created / destroyed / GC-finalized per kind, bytes for buffers and textures.
// Read back through cacheStats().acct. Wraps the device's create* methods, GPUBuffer/GPUTexture destroy and createView.
function installAcct(device) {
  const A = { kinds: {}, bufLive: 0, bufLiveBytes: 0, texLive: 0, texLiveBytes: 0, bufPeakBytes: 0, texPeakBytes: 0 };
  const K = k => A.kinds[k] || (A.kinds[k] = { created: 0, gc: 0 });
  const fr = typeof FinalizationRegistry === 'function' ? new FinalizationRegistry(k => { K(k).gc++; }) : null;
  const FB = { r8: 1, rg8: 2, rgba8: 4, bgra8: 4, r16: 2, rg16: 4, rgba16: 8, r32: 4, rg32: 8, rgba32: 16, depth24: 4, depth32: 4, depth16: 2, stencil8: 1, rgb10a2: 4, rg11b10: 4, rgb9e5: 4 };
  const fmtBpt = f => { for (const k in FB) if (f.startsWith(k)) return FB[k]; return 4; };
  const texBytes = d => {
    const sz = Array.isArray(d.size) ? d.size : [d.size.width, d.size.height || 1, d.size.depthOrArrayLayers || 1];
    const f = d.format || '', lv = d.mipLevelCount || 1;
    const bc = /^(bc|astc|etc2)/.test(f), bpt = bc ? (/^bc1|^etc2-rgb8a?unorm$|^etc2-rgb8unorm/.test(f) ? 8 : 16) : fmtBpt(f);
    const bw = /^astc-(\d+)x(\d+)/.exec(f), bwx = bw ? +bw[1] : 4, bhy = bw ? +bw[2] : 4;
    const d3 = d.dimension === '3d';
    let tot = 0, mw = sz[0], mh = sz[1] || 1, md = d3 ? (sz[2] || 1) : 1; const layers = d3 ? 1 : (sz[2] || 1);
    for (let l = 0; l < lv; l++) {
      tot += (bc ? Math.ceil(mw / bwx) * Math.ceil(mh / bhy) * bpt : mw * mh * bpt) * md * layers;
      mw = Math.max(1, mw >> 1); mh = Math.max(1, mh >> 1); md = Math.max(1, md >> 1);
    }
    return tot * ((d.sampleCount || 1) > 1 ? d.sampleCount : 1);
  };
  const wrap = (obj, name, kind, onNew) => {
    const orig = obj[name];
    obj[name] = function (...a) {
      const r = orig.apply(this, a);
      K(kind).created++;
      if (r && typeof r === 'object') { fr?.register(r, kind); onNew?.(r, a[0]); }
      else if (r && typeof r.then === 'function') r.then(o => { fr?.register(o, kind); });
      return r;
    };
  };
  wrap(device, 'createBuffer', 'buffer', (b, d) => { b.__acct = d.size; A.bufLive++; A.bufLiveBytes += d.size; if (A.bufLiveBytes > A.bufPeakBytes) A.bufPeakBytes = A.bufLiveBytes; K('buffer').bytes = (K('buffer').bytes || 0) + d.size; });
  wrap(device, 'createTexture', 'texture', (t, d) => { t.__acct = texBytes(d); A.texLive++; A.texLiveBytes += t.__acct; if (A.texLiveBytes > A.texPeakBytes) A.texPeakBytes = A.texLiveBytes; K('texture').bytes = (K('texture').bytes || 0) + t.__acct; });
  for (const [m, k] of [['createBindGroup', 'bindGroup'], ['createSampler', 'sampler'], ['createShaderModule', 'shaderModule'], ['createBindGroupLayout', 'bgl'], ['createPipelineLayout', 'pipeLayout'],
    ['createRenderPipeline', 'renderPipeline'], ['createRenderPipelineAsync', 'renderPipeline'], ['createRenderBundleEncoder', 'bundleEncoder']]) wrap(device, m, k);
  for (const [C, nm, fn] of [[globalThis.GPUBuffer, 'buffer', b => { A.bufLive--; A.bufLiveBytes -= b.__acct || 0; }], [globalThis.GPUTexture, 'texture', t => { A.texLive--; A.texLiveBytes -= t.__acct || 0; }]]) {
    if (!C || C.prototype.__acctWrapped) continue;
    const od = C.prototype.destroy; C.prototype.__acctWrapped = true;
    C.prototype.destroy = function () { if (this.__acct != null) { fn(this); this.__acct = null; K(nm).destroyed = (K(nm).destroyed || 0) + 1; } return od.call(this); };
  }
  if (globalThis.GPUTexture && !GPUTexture.prototype.__acctView) {
    GPUTexture.prototype.__acctView = true;
    const ov = GPUTexture.prototype.createView;
    GPUTexture.prototype.createView = function (d) { const v = ov.call(this, d); K('textureView').created++; fr?.register(v, 'textureView'); return v; };
  }
  if (globalThis.GPURenderBundleEncoder && !GPURenderBundleEncoder.prototype.__acctFin) {
    GPURenderBundleEncoder.prototype.__acctFin = true;
    const of = GPURenderBundleEncoder.prototype.finish;
    GPURenderBundleEncoder.prototype.finish = function (d) { const b = of.call(this, d); K('bundle').created++; fr?.register(b, 'bundle'); return b; };
  }
  device.__acct = A;
  return A;
}
// >>> astc encoder (tools/phone/astc_test.mjs cuts this block out and runs it alone)
// BC1 -> ASTC 4x4 LDR, block for block, for adapters with ASTC and no BC (iPhone, most Android): 16 B per block instead of the 64 B
// of RGBA8. Khronos Data Format 1.3, chapter 23. Endpoints are decodeBc's (565 floored to 8 bits), so the reference is decodeBc.
//   4 colours (c0 > c1): RGB direct, 2-bit weights 0,21,43,64 for 0,1/3,2/3,1: at most 2/255 off.
//   3 colours, no index 3: RGB direct, trit weights 0,32,64: exact, the midpoint at most 1/255 off.
//   index 3 = transparent black, alpha always exactly 0 or 255:
//     one opaque colour: RGBA direct (0,0,0,0) -> (colour,255), 2-bit weights 0 and 64: exact.
//     more, and the opaque/transparent mask is one of ASTC's two-partition patterns: RGB direct + luminance-alpha 0, 7-bit endpoints:
//       at most 1/255 off. (1-bit weights would leave 8-bit endpoints, but 16 weight bits are under the legal minimum of 24: 23.24.)
//     any other mask: dual plane, alpha on its own weights. Transparent texels then hold the block's darker colour, not black: 3.5% of
//       the punch-through blocks of the game's textures, 1.1/255 of mean colour difference over their transparent texels.
const ASTC = (() => {
  const rev8 = v => { let r = 0; for (let i = 0; i < 8; i++) if (v >> i & 1) r |= 128 >> i; return r; };
  const T2 = new Uint8Array(243);   // 5 trits (t0 + 3 t1 + ...) -> the packed trit byte: the decoder of 23.12, inverted
  for (let T = 255; T >= 0; T--) {
    let C, t0, t1, t2, t3, t4;
    if ((T >> 2 & 7) === 7) { C = (T >> 5) << 2 | T & 3; t4 = t3 = 2; }
    else { C = T & 31; if ((T >> 5 & 3) === 3) { t4 = 2; t3 = T >> 7; } else { t4 = T >> 7; t3 = T >> 5 & 3; } }
    if ((C & 3) === 3) { t2 = 2; t1 = C >> 4 & 1; t0 = (C >> 3 & 1) << 1 | (C >> 2 & 1) & ~(C >> 3); }
    else if ((C >> 2 & 3) === 3) { t2 = t1 = 2; t0 = C & 3; }
    else { t2 = C >> 4 & 1; t1 = C >> 2 & 3; t0 = (C >> 1 & 1) << 1 | (C & 1) & ~(C >> 1); }
    T2[t0 + 3 * t1 + 9 * t2 + 27 * t3 + 81 * t4] = T;
  }
  // Weights fill the block from bit 127 down, so the tables hold them bit-reversed. [0] straight, [1] endpoints swapped.
  // W3 holds 5 texels per entry, D3 the same 5 texels with an alpha weight (0 for index 3, else 2) after each colour weight.
  const W4 = [new Uint8Array(256), new Uint8Array(256)], W3 = [new Uint8Array(1024), new Uint8Array(1024)], D3 = [new Uint16Array(1024), new Uint16Array(1024)];
  const REV = Uint8Array.from({ length: 256 }, (_, v) => rev8(v)), EVEN = new Uint8Array(256), SPREAD = new Uint16Array(256);
  for (let v = 0; v < 256; v++) for (let i = 0; i < 8; i++) if (v >> i & 1) { SPREAD[v] |= 1 << 2 * i; if (!(i & 1)) EVEN[v] |= 1 << (i >> 1); }
  for (let f = 0; f < 2; f++) {
    for (let v = 0; v < 256; v++) { let o = 0; for (let i = 0; i < 4; i++) { let w = [0, 3, 1, 2][v >> 2 * i & 3]; if (f) w = 3 - w; o |= w << 2 * i; } W4[f][v] = rev8(o); }
    for (let v = 0; v < 1024; v++) {
      const w = []; let o = 0;
      for (let i = 0; i < 5; i++) { const k = v >> 2 * i & 3, c = [0, 2, 1, 0][k]; w.push(k === 3 ? 0 : f ? 2 - c : c, k === 3 ? 0 : 2); }
      const five = (a, st) => rev8(T2[w[a] + 3 * w[a + st] + 9 * w[a + 2 * st] + 27 * w[a + 3 * st] + 81 * w[a + 4 * st]]);
      W3[f][v] = five(0, 2); D3[f][v] = five(0, 1) << 8 | five(5, 1);
    }
  }
  // Mask of the texels in partition 1 -> pattern index + 1 (two partitions, 4x4: a "small block"), 23.21. Built at first use.
  let seeds = null;
  const patterns = () => {
    seeds = new Uint16Array(65536);
    for (let idx = 0; idx < 1024; idx++) {
      const seed = idx + 1024;
      let p = seed; p ^= p >>> 15; p = p - (p << 17) >>> 0; p = p + (p << 7) >>> 0; p = p + (p << 4) >>> 0; p = (p ^ p >>> 5) >>> 0; p = p + (p << 16) >>> 0;
      p = (p ^ p >>> 7) >>> 0; p = (p ^ p >>> 3) >>> 0; p = (p ^ p << 6) >>> 0; p = (p ^ p >>> 17) >>> 0;
      const sq = s => (p >>> s & 15) ** 2, sa = seed & 2 ? 4 : 5, sh1 = seed & 1 ? sa : 5, sh2 = seed & 1 ? 5 : sa;
      const s1 = sq(0) >> sh1, s2 = sq(4) >> sh2, s3 = sq(8) >> sh1, s4 = sq(12) >> sh2;
      let m = 0;
      for (let i = 0; i < 16; i++) {
        const x = (i & 3) * 2, y = (i >> 2) * 2;
        if ((s1 * x + s2 * y + (p >>> 14) & 63) < (s3 * x + s4 * y + (p >>> 10) & 63)) m |= 1 << i;
      }
      seeds[m] ||= idx + 1;
    }
  };
  const B = new Uint32Array(4), E = new Uint8Array(6), P = new Uint8Array(9);
  const put = (at, v, n) => { const w = at >> 5, s = at & 31; B[w] |= v << s; if (s + n > 32) B[w + 1] |= v >>> 32 - s; };
  const even = v => EVEN[v & 255] | EVEN[v >>> 8 & 255] << 4 | EVEN[v >>> 16 & 255] << 8 | EVEN[v >>> 24] << 12;   // bits 0,2,4... -> a texel mask
  const rev16 = v => REV[v & 255] << 8 | REV[v >> 8];
  const stat = { blocks: 0, one: 0, part: 0, dual: 0 };
  // A block that uses index 3. P = r,g,b of indices 0,1,2 (2 = the midpoint); the result is in B.
  function punch(c0, c1, bits) {
    const l = even(bits), h = even(bits >>> 1), clear = l & h, i1 = l & ~h, i2 = h & ~l, u0 = (l | h) !== 0xffff, u1 = i1 !== 0, u2 = i2 !== 0;
    const n = u0 + u1 + u2;
    B[0] = B[1] = B[2] = B[3] = 0;
    P[0] = (c0 >> 11) * 255 / 31; P[1] = (c0 >> 5 & 63) * 255 / 63; P[2] = (c0 & 31) * 255 / 31;
    P[3] = (c1 >> 11) * 255 / 31; P[4] = (c1 >> 5 & 63) * 255 / 63; P[5] = (c1 & 31) * 255 / 31;
    P[6] = P[0] + P[3] >> 1; P[7] = P[1] + P[4] >> 1; P[8] = P[2] + P[5] >> 1;
    if (n < 2 || c0 === c1) {
      stat.one++;
      B[0] = 0x042 | 12 << 13;
      if (!n) return;
      const a = u0 || c0 === c1 ? 0 : u1 ? 3 : 6;
      put(25, P[a], 8); put(41, P[a + 1], 8); put(57, P[a + 2], 8); put(73, 255, 8);
      const op = ~clear & 0xffff; B[3] = rev16(SPREAD[op & 255] * 3) << 16 | rev16(SPREAD[op >> 8] * 3);
      return;
    }
    if (!seeds) patterns();
    let seed = seeds[clear], tp = 1;
    if (!seed) { seed = seeds[~clear & 0xffff]; tp = 0; }
    // e0, e1: darker first (RGB direct swaps and blue-contracts when the second sum is the smaller). Without a pattern a block of two
    // colours has 1-bit weights and 8-bit endpoints, exact; the other shapes have trit weights and 7-bit endpoints.
    const q = seed || n === 3 ? 7 : 8;
    let lo = 0, hi = 3;
    if (q === 8) { lo = u0 ? 0 : 3; hi = u2 ? 6 : 3; }
    if (P[hi] + P[hi + 1] + P[hi + 2] < P[lo] + P[lo + 1] + P[lo + 2]) { const t = lo; lo = hi; hi = t; }
    let f = lo === 3 ? 1 : 0;
    for (let k = 0; k < 3; k++) { E[2 * k] = P[lo + k]; E[2 * k + 1] = P[hi + k]; }
    if (q === 7) {   // to the nearest bit-replicated 7-bit level; rounding may turn the order of two close sums around
      let s0 = 0, s1 = 0;
      for (let k = 0; k < 6; k++) { let b = E[k] >> 1; const v = E[k]; if ((b << 1 | b >> 6) < v && b < 127 && (b + 1 << 1 | b + 1 >> 6) <= v) b++; E[k] = b; if (k & 1) s1 += b << 1 | b >> 6; else s0 += b << 1 | b >> 6; }
      if (s1 < s0) { f ^= 1; for (let k = 0; k < 6; k += 2) { const t = E[k]; E[k] = E[k + 1]; E[k + 1] = t; } }
    }
    if (seed) {
      stat.part++;
      B[0] = 0x051 | 1 << 11 | seed - 1 << 13;
      put(23, 2 | (tp ? 1 : 2) << 2, 4);   // classes: RGB direct (8) for the opaque partition, luminance-alpha direct (4) for the clear one
      const at = 29 + (tp ? 0 : 28), t = W3[f];
      for (let k = 0; k < 6; k++) put(at + k * 7, E[k], 7);
      B[3] |= t[bits & 1023] << 24 | t[bits >>> 10 & 1023] << 16 | t[bits >>> 20 & 1023] << 8 | t[bits >>> 30] & 0xc0;
      return;
    }
    stat.dual++;
    B[0] = 0x400 | (q === 7 ? 0x051 : 0x041) | 12 << 13;
    for (let k = 0; k < 6; k++) put(17 + k * q, E[k], q);
    put(17 + 7 * q, (1 << q) - 1, q);
    if (q === 7) {
      const t = D3[f], last = t[bits >>> 30];
      B[3] = t[bits & 1023] << 16 | t[bits >>> 10 & 1023];
      B[2] |= t[bits >>> 20 & 1023] << 16 | last & 0xf000 | 3 << 10;
    } else {
      const top = hi === 6 ? i2 : hi === 3 ? i1 : ~(l | h) & 0xffff;   // the texels of e1
      const op = ~clear & 0xffff, a = SPREAD[top & 255] | SPREAD[op & 255] << 1, b = SPREAD[top >> 8] | SPREAD[op >> 8] << 1;
      B[3] = rev16(a) << 16 | rev16(b);
      put(94, 3, 2);   // the second plane drives alpha
    }
  }
  let scratch = new Uint32Array(1 << 16);
  // Same arguments as decodeBc; returns tightly packed rows of ceil(w / 4) blocks. One grow-only scratch: writeTexture copies out of it.
  function fromBc1(src, off, bpr, w, h) {
    const bx = w + 3 >> 2, by = h + 3 >> 2, need = bx * by * 4;
    if (scratch.length < need) scratch = new Uint32Array(Math.max(need, scratch.length * 2));
    const out = scratch;
    let o = 0;
    for (let y = 0; y < by; y++) for (let x = 0, p = off + y * bpr; x < bx; x++, p += 8, o += 4) {
      const c0 = src[p] | src[p + 1] << 8, c1 = src[p + 2] | src[p + 3] << 8;
      const four = c0 > c1, bits = src[p + 4] | src[p + 5] << 8 | src[p + 6] << 16 | src[p + 7] << 24;
      if (!four && bits & bits >>> 1 & 0x55555555) { punch(c0, c1, bits); out[o] = B[0]; out[o + 1] = B[1]; out[o + 2] = B[2]; out[o + 3] = B[3]; continue; }
      let r0 = (c0 >> 11) * 255 / 31 | 0, r1 = (c1 >> 11) * 255 / 31 | 0, g0 = (c0 >> 5 & 63) * 255 / 63 | 0, g1 = (c1 >> 5 & 63) * 255 / 63 | 0,
        b0 = (c0 & 31) * 255 / 31 | 0, b1 = (c1 & 31) * 255 / 31 | 0, f = 0;
      if (r1 + g1 + b1 < r0 + g0 + b0) { let t = r0; r0 = r1; r1 = t; t = g0; g0 = g1; g1 = t; t = b0; b0 = b1; b1 = t; f = 1; }
      out[o] = (four ? 0x10042 : 0x10051) | r0 << 17 | r1 << 25;
      out[o + 1] = r1 >> 7 | g0 << 1 | g1 << 9 | b0 << 17 | b1 << 25;
      out[o + 2] = b1 >> 7;
      if (four) { const t = W4[f]; out[o + 3] = t[bits & 255] << 24 | t[bits >>> 8 & 255] << 16 | t[bits >>> 16 & 255] << 8 | t[bits >>> 24]; }
      else { const t = W3[f]; out[o + 3] = t[bits & 1023] << 24 | t[bits >>> 10 & 1023] << 16 | t[bits >>> 20 & 1023] << 8 | t[bits >>> 30] & 0xc0; }
    }
    stat.blocks += bx * by;
    return new Uint8Array(out.buffer, 0, need * 4);
  }
  return { fromBc1, stat };
})();
// <<< astc encoder
// BC1 as ASTC on adapters without BC. globalThis.RN_ASTC = true | false (an init script, ?gpuworker=0) overrides it for a test.
const ASTC_ON = true;
const ETC2_ON = true;
// ---- Universal GPU pass eliminations (self-contained WGSL helpers; verified on ch2_street.gpk 1448..1452) ----
// PS127014 AA: the 8 outer taps only matter when the center sample r3 is invalid (r0.z < 0); sample r3 first and branch.
function rnGfxAaBranch(code) {
  if (!code.includes('r0.z = dot(r2.xyz, r4.xyz);') || !code.includes('r0 = select(r1, r3, r0.zzzz >= vec4f(0.0));')) return code;
  const startMarker = '  r1 = vec4f((up.pc[74].xx * r0.xy + i.t0.xy), r1.zw);';
  const endMarker = '  r0 = select(r1, r3, r0.zzzz >= vec4f(0.0));';
  const i0 = code.indexOf(startMarker), i1 = code.indexOf(endMarker);
  if (i0 < 0 || i1 < 0) return code;
  const block = code.slice(i0, i1)
    .replaceAll('textureSample(x8, s8, ', 'textureSampleLevel(x8, s8, ')
    .replace(/textureSampleLevel\(x8, s8, ([^;]+)\);/g, 'textureSampleLevel(x8, s8, $1, 0.0);');
  const before = code.slice(0, i0);
  const after = code.slice(i1 + endMarker.length);
  return before + '  r3 = textureSampleLevel(x8, s8, i.t0.xy, 0.0);\n  if (r0.z < 0.0) {\n' + block.replace('  r3 = textureSampleLevel(x8, s8, i.t0.xy, 0.0);\n', '') + '    r0 = r1;\n  } else {\n    r0 = r3;\n  }' + after;
}
// Safe d3d_rcp(d3d_rsq(x)) -> sqrt(abs(x)) folding. If the dst is clobbered later, save abs(x) before tmp changes.
function rnGfxFoldRsqRcp(code) {
  const lines = code.split('\n');
  let changed = 0;
  for (let i = 0; i < lines.length - 1; i++) {
    const m1 = lines[i].match(/^(\s*)(r\d+\.[xyzw]) = d3d_rsq\(([^;]+)\);$/);
    if (!m1) continue;
    const [, indent, tmp, expr] = m1;
    const tmpEsc = tmp.replace('.', '\\.');
    const m2 = lines[i + 1].match(new RegExp(`^\\s*(r\\d+\\.[xyzw]|o\\.\\w+|oC\\d+\\.\\w+) = d3d_rcp\\(${tmpEsc}\\);$`));
    if (!m2) continue;
    const dst = m2[1];
    const tmpRe = new RegExp(`\\b${tmpEsc}\\b`);
    if (dst === tmp) {
      lines[i] = `${indent}${dst} = sqrt(abs(${expr}));`;
      lines[i + 1] = `${indent}// rsq+rcp folded`;
    } else {
      const rest = lines.slice(i + 2).join('\n');
      if (!tmpRe.test(rest)) {
        lines[i] = `${indent}${dst} = sqrt(abs(${expr}));`;
        lines[i + 1] = `${indent}// rsq+rcp folded`;
      } else {
        lines[i] = `${indent}let _rsq_in_${i} = abs(${expr}); ${tmp} = select(select(inverseSqrt(_rsq_in_${i}), 3.4028234e38, _rsq_in_${i} == 0.0), 1.0, _rsq_in_${i} == 1.0);`;
        lines[i + 1] = `${indent}${dst} = sqrt(_rsq_in_${i});`;
      }
    }
    changed++;
  }
  return changed ? lines.join('\n') : code;
}
// Shader content tags: _RainOrSnow particles, PS17159 identity gamma, and SSAO P3/P4/P5 passes (no hardcoded D3D9 IDs).
function rnGfxShaderTags(code, isPs) {
  const ssaoBlur = isPs && code.includes('1.53787005e-05, 0.00392156886');
  return {
    isSnow: isPs && code.includes('x10, s10, r0.xz') && (code.match(/discard/g) || []).length >= 4,
    isGamma: isPs && code.includes('d3d_log(r0.x)') && code.includes('up.pc[0].x') && code.includes('exp2(r0.x)') && code.length < 1500,
    isSsaoGen: isPs && code.includes('0.00420984579') && code.includes('0.188679248'),
    isSsaoHBlur: ssaoBlur && code.includes('oC0 = vec4f(r5.xyz, oC0.w)'),
    isSsaoVBlur: ssaoBlur && code.includes('oC0 = vec4f(k0.zzz, oC0.w)'),
  };
}
async function openGpu(M, canvas, report, onFirst, opts) {
  const adapter = await gpuAdapter(opts.compat);
  // Every one is optional, with its own fallback: no BC -> BC1 as ASTC 4x4 where there is ASTC, else CPU BC1/2/3 decode to rgba8unorm; no BC 3D -> the same for
  // volume textures; no float32-filterable -> unfilterable sample type (nearest); no float32-blendable -> blend off on
  // 32-bit float targets. Depth is always depth24plus-stencil8 (core), so depth32float-stencil8 is not asked for.
  // Limits stay at the WebGPU defaults, the floor every conformant adapter (integrated, mobile, D3D12, Vulkan) meets.
  const want = ['texture-compression-bc', 'texture-compression-bc-sliced-3d', 'float32-filterable', 'float32-blendable'];
  const requiredFeatures = want.filter(f => adapter.features.has(f));
  // Asked for only without BC, so an adapter with BC keeps its device and its path unchanged.
  const wantAstc = (globalThis.RN_ASTC ?? ASTC_ON) && !adapter.features.has('texture-compression-bc') && adapter.features.has('texture-compression-astc');
  if (wantAstc) requiredFeatures.push('texture-compression-astc');
  // BC2/BC3 -> ETC2-RGBA8 (8-level EAC alpha, 4x smaller than RGBA8) on non-BC adapters (iOS Safari, Android Mali/Adreno).
  const wantEtc2 = (globalThis.RN_ETC2 ?? ETC2_ON) && !adapter.features.has('texture-compression-bc') &&
    adapter.features.has('texture-compression-etc2') && typeof globalThis.BC2ETC_GPU === 'function' &&
    (adapter.limits.maxStorageBuffersPerShaderStage ?? 4) >= 2;
  if (wantEtc2) requiredFeatures.push('texture-compression-etc2');
  const device = await adapter.requestDevice({ requiredFeatures, requiredLimits: stageLimits(adapter) });
  const acct = opts.reportStats ? installAcct(device) : null;   // ?gpustats=1: wraps every create* call, off in play
  const has = f => device.features.has(f);
  // Compatibility mode (OpenGL ES 3.1 / D3D11 adapters) has no bgra8unorm-srgb and binds a texture with one view dimension
  // only: D3DFMT_A8R8G8B8 lives as rgba8unorm there (red and blue swapped on upload and readback) and cubes say so up front.
  const compat = 'maxStorageBuffersInVertexStage' in device.limits && !has('core-features-and-limits');
  const splitPreSubmit = compat || /adreno|qualcomm|mali/i.test(`${adapter.info?.vendor || ''} ${adapter.info?.architecture || ''}`);
  const useAstc = wantAstc && !compat;   // compatibility mode keeps RGBA8: not tested there
  const useEtc2 = wantEtc2 && has('texture-compression-etc2');
  let etcConv = null, etcUsed = 0;
  const etcDying = [];
  if (useEtc2) {
    try {
      const c = globalThis.BC2ETC_GPU(device);
      await c.pipelineReady;
      etcConv = c;
    } catch (e) {
      report?.('gpu.js: bc2etc_gpu init failed, using RGBA8 fallback: ' + (e?.message || e));
    }
  }
  const cfmt = f => compat && f === 'bgra8unorm' ? 'rgba8unorm' : f;
  const swapRB = (u8, off, len) => {
    const o = u8.slice(off, off + len), v = new Uint32Array(o.buffer, 0, len >>> 2);
    for (let i = 0; i < v.length; i++) { const x = v[i]; v[i] = (x & 0xff00ff00) | (x >>> 16 & 0xff) | (x & 0xff) << 16; }
    return o;
  };
  // The draw table is two read-only storage buffers seen by both stages; an adapter without them takes the uniform path.
  const dtOk = ['maxStorageBuffersInVertexStage', 'maxStorageBuffersInFragmentStage'].every(k => !(device.limits[k] < 2));
  // Compatibility mode cannot reinterpret a texture as sRGB (no viewFormats): every view keeps the texture's format and the
  // shaders decode sRGB samples and encode an sRGB target themselves (compatSrgb), from the masks host/d3d9.c puts in um.af.z
  // under RN_SRGB_UM. The draw-table path is off there: its pool rewrite of `um` is not wired for those masks.
  const SRGB = compat ? {} : SRGB_CORE;
  const useBundle = opts.bundle !== false && dtOk && !compat;
  let curUniBase = 0, emptyPsMod = null, restoreGen = 0;
  const EMPTY_PS = '@fragment fn main() -> @location(0) vec4f { return vec4f(0.0); }';
  const pipeText = new WeakMap();        // WebKit: shader module -> its WGSL, pipeline layout -> its entries, for web/pipe_helper.js
  const getEmptyPsMod = () => {
    if (!emptyPsMod) { emptyPsMod = device.createShaderModule({ code: EMPTY_PS }); pipeText.set(emptyPsMod, EMPTY_PS); }
    return emptyPsMod;
  };
  const missing = want.filter(f => !requiredFeatures.includes(f));
  report(`gpu.js: adapter ${adapter.info?.vendor || '?'} ${adapter.info?.architecture || ''}; features ${requiredFeatures.join(' ')}${missing.length ? '; fallback for ' + missing.join(' ') : ''}; bundle=${useBundle ? 'dt+icb' : dtOk ? 'off' : 'off (no vertex storage)'}${compat ? '; compatibility mode' : ''}`);
  let errors = 0, lost = false, stopped = false, pumping = false;
  let pcTimer = 0, paceTimer = 0, rafTimer = 0, paceRafOn = true, paceHeld = null;
  const onLoss = gpuWaitGroup(), onAbort = gpuWaitGroup();
  const fail = msg => { throw new Error('gpu.js: ' + msg); };
  const once = new Set(), note = (k, msg) => { if (!once.has(k)) { once.add(k); report('gpu.js: ' + msg); } };
  const box = M._rn_gpu_mailbox() >>> 2;
  // A worker that grows the heap leaves this thread's views at the old length (Emscripten refreshes them only in its own
  // glue): past it, subarray() is empty and h[i] is undefined ("command 0"). Call before reading a guest address.
  if (!M.HEAPF32 || M.HEAPF32.buffer !== M.HEAPU8.buffer) M.HEAPF32 = new Float32Array(M.HEAPU8.buffer);
  const views = () => {
    const b = M.wasmMemory?.buffer;
    if (b && M.HEAPU8.buffer !== b) {
      M.HEAPU8 = new Uint8Array(b); M.HEAP32 = new Int32Array(b); M.HEAPU32 = new Uint32Array(b); M.HEAPF32 = new Float32Array(b);
    }
  };
  views();
  // What the game has asked for up to the last packet run, in the mailbox's own counts: the answers a lost device owes.
  const asked = { shown: Atomics.load(M.HEAP32, box + B_SHOWN), reads: Atomics.load(M.HEAP32, box + B_READS), queries: Atomics.load(M.HEAP32, box + B_QUERIES) };
  function postAnswered() {
    for (const [w, n] of [[B_SHOWN, asked.shown], [B_READS, asked.reads], [B_QUERIES, asked.queries]]) { Atomics.store(M.HEAP32, box + w, n | 0); ringNotify(M.HEAP32, box, w); }
  }
  const writeGuest32 = (ptr, v) => {
    views();
    if (ptr && ptr % 4 === 0 && ptr + 4 <= M.HEAPU8.length) {
      if (typeof SharedArrayBuffer !== 'undefined' && M.HEAPU32.buffer instanceof SharedArrayBuffer) {
        Atomics.store(M.HEAPU32, ptr >>> 2, v >>> 0);
      } else {
        M.HEAPU32[ptr >>> 2] = v >>> 0;
      }
    } else note('qptr', `query result pointer ${ptr} outside the heap (replay dump?)`);
  };
  const qPending = [], qLiveEnds = new Set();
  function answerPendingQueriesOnLost() {
    for (const ends of qLiveEnds) {
      for (let ei = 0; ei < ends.length; ei++) if (ends[ei].kind === 1) writeGuest32(ends[ei].ptr, 1024);
    }
    qLiveEnds.clear();
    for (let ei = 0; ei < qPending.length; ei++) if (qPending[ei].kind === 1) writeGuest32(qPending[ei].ptr, 1024);
    qPending.length = 0;
  }
  device.addEventListener('uncapturederror', e => { if (!lost && errors++ < 30) report('webgpu: ' + (e.error?.message || e.error || 'unknown')); });
  device.lost.then(i => {
    if (lost) return;
    lost = true;
    onLoss.cancel();
    onAbort.cancel();
    report(`webgpu: device lost (${i.reason}): ${i.message}`);
    if (pcTimer) { clearTimeout(pcTimer); pcTimer = 0; }
    if (paceTimer) { clearTimeout(paceTimer); paceTimer = 0; }
    if (rafTimer) { clearInterval(rafTimer); rafTimer = 0; }
    paceRafOn = false; paceHeld = null;
    if (pumping) {
      views();
      answerPendingQueriesOnLost();
      postAnswered();                        // answers still in flight on the old device will never come
      Atomics.notify(M.HEAP32, box + B_SEQ);  // the pump may be parked: it wakes, sees the loss and ends
    }
    opts.onLost?.();
  });

  // Safari/WebKit compatibility: probe whether queue.writeBuffer/writeTexture accept SharedArrayBuffer-backed views.
  // On Chrome and modern WebKit this is true (zero-copy); older WebKit builds fall back to a slice copy.
  let sabWriteOk = true;
  if (typeof SharedArrayBuffer !== 'undefined' && M.HEAPU8.buffer instanceof SharedArrayBuffer) {
    const pb = device.createBuffer({ size: 4, usage: GPUBufferUsage.COPY_DST });
    try { device.queue.writeBuffer(pb, 0, M.HEAPU8, 0, 4); } catch { sabWriteOk = false; note('sabwrite', 'queue.writeBuffer rejects SharedArrayBuffer: using slice copy fallback'); }
    pb.destroy();
  }
  // Reusable non-SAB staging buffer for browsers where queue.writeBuffer/writeTexture reject SharedArrayBuffer
  // (measured on Firefox 160.0.1 wgpu: avoids ~80 MB/s of per-call u8.slice() GC churn).
  let sabScratch = new Uint8Array(0);
  const copyFromSab = (u8, off, len) => {
    if (len > sabScratch.byteLength) sabScratch = new Uint8Array(len > (8 << 20) ? len : Math.max(len, sabScratch.byteLength * 2, 65536));
    const view = sabScratch.subarray(0, len);
    view.set(u8.subarray(off, off + len));
    if (sabScratch.byteLength > (8 << 20) && len <= (2 << 20)) sabScratch = new Uint8Array(2 << 20);
    return view;
  };
  const qWriteBuf = (buf, off, u8, srcOff, size) => {
    cumStats.wbCalls++; cumStats.wbBytes += size;
    if (sabWriteOk || !(u8.buffer instanceof SharedArrayBuffer)) device.queue.writeBuffer(buf, off, u8, srcOff, size);
    else device.queue.writeBuffer(buf, off, copyFromSab(u8, srcOff, size));
  };
  const qWriteTex = (dst, u8, off, len, layout, size) => {
    const src = (sabWriteOk || !(u8.buffer instanceof SharedArrayBuffer)) ? u8.subarray(off, off + len) : copyFromSab(u8, off, len);
    device.queue.writeTexture(dst, src, layout, size);
  };

  // D3DCOLOR elements: 'unorm8x4-bgra' where the browser has it, else unorm8x4 + a WGSL .bgra swizzle.
  let bgraOk = true;
  device.pushErrorScope('validation');
  try {
    const m = device.createShaderModule({ code: '@vertex fn vs(@location(0) c: vec4f) -> @builtin(position) vec4f { return c; } @fragment fn fs() -> @location(0) vec4f { return vec4f(1.0); }' });
    device.createRenderPipeline({ layout: 'auto', vertex: { module: m, entryPoint: 'vs', buffers: [{ arrayStride: 4, attributes: [{ shaderLocation: 0, offset: 0, format: 'unorm8x4-bgra' }] }] },
      fragment: { module: m, entryPoint: 'fs', targets: [{ format: 'rgba8unorm' }] } });
  } catch { bgraOk = false; }
  if (await onLoss.wait(device.popErrorScope().catch(() => null))) bgraOk = false;

  const ctx = canvas.getContext('webgpu');
  const screenFormat = navigator.gpu.getPreferredCanvasFormat();
  ctx.configure({ device, format: screenFormat, alphaMode: 'opaque', usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_DST });
  if (M.HEAPU32[box + B_ABI] !== GPU_ABI) fail(`host/gpu.h is ABI ${M.HEAPU32[box + B_ABI]}, this file ${GPU_ABI}`);
  const ownStore = opts.ownStore || null;
  const ownTexBc = opts.ownTexBc || new Map();
  Atomics.store(M.HEAP32, box + B_OWN, ownStore && !ownStore.failed ? 1 : 2);
  if (ownStore) ownStore.onFail = () => { Atomics.store(M.HEAP32, box + B_OWN, 2); report('gpu.js: ownStore: disk full, the game keeps its copies in memory from here on'); };
  // ids are < 131072 (host/gpu.h GPU_MAXID): arrays behind a Map-shaped face with O(1) live size tracking
  class IdMap {
    constructor() { this.a = []; this.size = 0; }
    get(i) { return this.a[i]; }
    set(i, v) { if (this.a[i] === undefined && v !== undefined) this.size++; else if (this.a[i] !== undefined && v === undefined) this.size--; this.a[i] = v; }
    delete(i) { if (this.a[i] !== undefined) { this.a[i] = undefined; this.size--; } }
    has(i) { return this.a[i] !== undefined; }
  }
  const res = new IdMap();               // id -> image {tex, gf, fmt, w, h, d, levels, layers, kind, views, used, clear}
  const bufs = new IdMap();              // id -> {buf, size, kind, used}
  const resA = res.a, bufsA = bufs.a;
  const shaders = new IdMap(), decls = new IdMap();
  const pipeArr = [], bindArr = [];      // GPU_PIPE / GPU_BINDS ids -> {p, order, sten, blend} / {bg, imgs, tids}
  let livePipes = 0, liveBinds = 0, createdTextures = 0, destroyedTextures = 0, createdBuffers = 0, destroyedBuffers = 0;

  // ---- the screen: Present copies the back buffer into a queued texture shown at the next animation frame --------
  // RN_PACE.iv: the last 1024 intervals between shown frames in ms (ring, RN_PACE.n written), for tools/air/web_boot.mjs p50/p95/max.
  // When running inside web/gpu_worker.js, opts.paceSab shares the ring with the page thread zero-copy.
  const paceSab = opts.paceSab || null;
  const paceIv = paceSab ? new Float32Array(paceSab, 0, 1024) : new Float32Array(1024);
  const paceHdr = paceSab ? new Int32Array(paceSab, 4096, 4) : null;
  const prevPace = !paceHdr && opts.restore ? globalThis.RN_PACE : null;
  const RN_PACE = globalThis.RN_PACE = { shown: paceHdr ? paceHdr[1] : (prevPace?.shown || 0), iv: prevPace?.iv || paceIv, n: paceHdr ? paceHdr[0] : (prevPace?.n || 0), last: prevPace?.last || 0 };   // a replaced device goes on counting
  const recordPace = () => {
    RN_PACE.shown++;
    const now = performance.now();
    if (RN_PACE.last) {
      const idx = RN_PACE.n++;
      paceIv[idx & 1023] = now - RN_PACE.last;
      if (paceHdr) Atomics.store(paceHdr, 0, RN_PACE.n);
    }
    if (paceHdr) Atomics.store(paceHdr, 1, RN_PACE.shown);
    RN_PACE.last = now;
  };
  // The screen: gamma ramp, FXAA and the canvas resample (SCREEN_WGSL). One explicit layout so every screen pipeline
  // takes the same bind group (src, ramp LUT, linear clamp sampler).
  const screenMod = device.createShaderModule({ code: SCREEN_WGSL });
  const screenSampler = device.createSampler({ magFilter: 'linear', minFilter: 'linear', addressModeU: 'clamp-to-edge', addressModeV: 'clamp-to-edge' });
  const screenBgl = device.createBindGroupLayout({ entries: [
    { binding: 0, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'float' } },
    { binding: 1, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'float' } },
    { binding: 2, visibility: GPUShaderStage.FRAGMENT, sampler: { type: 'filtering' } }] });
  const screenLayout = device.createPipelineLayout({ bindGroupLayouts: [screenBgl] });
  const mkScreenPipe = (entryPoint, format) => device.createRenderPipeline({ layout: screenLayout, vertex: { module: screenMod, entryPoint: 'vs' },
    fragment: { module: screenMod, entryPoint, targets: [{ format }] } });
  const screenPipe = mkScreenPipe('fs', screenFormat);
  // Present-time edge AA: default SMAA 1x; ?aa=fxaa FXAA 3.11 quality (sharp settings); ?aa=0 off. ?af=0 keeps the game's
  // own anisotropy (default: trilinear mipmapped samplers get 16x, as a driver override would).
  const aaMode = opts.aa === '0' || opts.aa === 'off' ? 'off' : opts.aa === 'fxaa' ? 'fxaa' : 'smaa';
  const aaOn = aaMode !== 'off';
  const afForce = opts.af === undefined || opts.af === null || opts.af === '' ? 16 : Math.max(0, Math.min(16, opts.af | 0));
  const fxaaPipe = aaMode === 'fxaa' ? mkScreenPipe('fsFxaa', screenFormat) : null;
  const fxaaRawPipe = aaMode === 'fxaa' ? mkScreenPipe('fsFxaaRaw', screenFormat) : null;
  const downPipe = mkScreenPipe('fsDown', screenFormat);
  let aaTmp = null;                      // frame-sized AA output feeding the area resample (canvas smaller than the frame)
  // SMAA 1x: web/smaa_ace.js (stencil8 early-cull, textureLoad blend, fused area downscale, no frame-sized temp).
  let smaaFast = null;
  if (aaMode === 'smaa') {
    const T = GPUTextureUsage;
    const area = device.createTexture({ size: [160, 80], format: 'rg8unorm', usage: T.TEXTURE_BINDING | T.COPY_DST });
    const search = device.createTexture({ size: [64, 16], format: 'r8unorm', usage: T.TEXTURE_BINDING | T.COPY_DST });
    device.queue.writeTexture({ texture: area }, await inflateB64(SMAA_AREA_Z), { bytesPerRow: 320 }, [160, 80]);
    device.queue.writeTexture({ texture: search }, await inflateB64(SMAA_SEARCH_Z), { bytesPerRow: 64 }, [64, 16]);
    smaaFast = createSmaaFast(device, SCREEN_WGSL, SMAA_WGSL, screenBgl, screenFormat, area.createView(), search.createView());
  }
  function aaTarget(w, h) {
    if (aaTmp && aaTmp.w === w && aaTmp.h === h) return aaTmp;
    if (aaTmp) aaTmp.tex.destroy();
    const tex = device.createTexture({ size: [w, h], format: screenFormat, usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING });
    return aaTmp = { w, h, tex, view: tex.createView(), bind: device.createBindGroup({ layout: screenBgl,
      entries: [{ binding: 0, resource: tex.createView() }, { binding: 1, resource: lut.createView() }, { binding: 2, resource: screenSampler }] }) };
  }
  // Draws a w x h frame (bind) onto outView (or canvas): same size -> AA (or plain ramp); smaller canvas -> AA at frame size,
  // then the exact area resample. Bilinear single taps never minify the frame.
  function drawScreen(e, bind, w, h, outView = null) {
    const same = canvas.width === w && canvas.height === h;
    const dstView = () => outView || ctx.getCurrentTexture().createView();
    if (smaaFast) {
      smaaFast.encode(e, bind, w, h, dstView(), same, gammaId);
      return;
    }
    const pass = (view, pipe, bg, bg1) => {
      const p = e.beginRenderPass({ colorAttachments: [{ view, loadOp: 'clear', storeOp: 'store' }] });
      p.setPipeline(pipe); p.setBindGroup(0, bg); if (bg1) p.setBindGroup(1, bg1); p.draw(3); p.end();
    };
    if (same) { pass(dstView(), aaOn ? fxaaPipe : screenPipe, bind); return; }
    if (aaOn) { const t = aaTarget(w, h); pass(t.view, fxaaRawPipe, bind); bind = t.bind; }
    pass(dstView(), downPipe, bind);
  }
  let prevDraws = 0;
  const maxTexDim = device.limits?.maxTextureDimension2D || 8192;
  const MAX_CANVAS_W = 1920, MAX_CANVAS_H = 1080;
  let lastGameW = 0, lastGameH = 0, extCanvasW = 0, extCanvasH = 0;
  function clampCanvasDims(pw, ph, capW, capH) {
    const mw = Math.min(maxTexDim, MAX_CANVAS_W, capW > 0 ? capW : MAX_CANVAS_W);
    const mh = Math.min(maxTexDim, MAX_CANVAS_H, capH > 0 ? capH : MAX_CANVAS_H);
    if (pw > mw || ph > mh) {
      const s = Math.min(mw / pw, mh / ph);
      pw = Math.max(1, Math.round(pw * s));
      ph = Math.max(1, Math.round(ph * s));
    }
    return [pw, ph];
  }
  function setCanvasSize(pw, ph) {
    extCanvasW = pw > 0 ? Math.max(1, Math.min(maxTexDim, pw | 0)) : 0;
    extCanvasH = ph > 0 ? Math.max(1, Math.min(maxTexDim, ph | 0)) : 0;
    if (extCanvasW && extCanvasH) {
      const [cw, ch] = clampCanvasDims(extCanvasW, extCanvasH, lastGameW, lastGameH);
      if (canvas.width !== cw || canvas.height !== ch) { canvas.width = cw; canvas.height = ch; }
    }
  }
  function setGameAspect(w, th) {
    if (w !== lastGameW || th !== lastGameH) {
      lastGameW = w; lastGameH = th;
      if (canvas.dataset) { canvas.dataset.gameW = String(w); canvas.dataset.gameH = String(th); }
      if (canvas.style?.setProperty && th > 0) canvas.style.setProperty('--ar', String(w / th));
      opts.onAspect?.(w, th);
    }
  }
  function syncCanvasSize(w, th) {
    setGameAspect(w, th);
    let pw = w, ph = th;
    if (extCanvasW && extCanvasH) {
      pw = extCanvasW; ph = extCanvasH;
    } else if (typeof window !== 'undefined' && typeof canvas.getBoundingClientRect === 'function') {
      const r = canvas.getBoundingClientRect();
      if (r.width > 0 && r.height > 0) {
        const dpr = Math.min(window.devicePixelRatio || 1, 2);
        pw = Math.max(1, Math.round(r.width * dpr));
        ph = Math.max(1, Math.round(r.height * dpr));
      }
    }
    [pw, ph] = clampCanvasDims(pw, ph, w, th);
    if (canvas.width !== pw || canvas.height !== ph) { canvas.width = pw; canvas.height = ph; }
  }
  const lut = device.createTexture({ size: [256, 1], format: 'rgba8unorm', usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
  const lutData = new Uint8Array(1024);
  for (let i = 0; i < 256; i++) lutData.set([i, i, i, 255], 4 * i);
  device.queue.writeTexture({ texture: lut }, lutData, { bytesPerRow: 1024 }, [256, 1]);
  let gammaId = true;
  const shownQ = [], freeQ = [];
  // 'paced' (default): mailbox. Each Present draws straight into the canvas (the compositor latches the newest frame at vsync),
  // and the guest's screen wait (host/gpu.c gpu_wait) is released on a display-period clock instead of by rAF, so the game runs at
  // the display rate without the rAF hop, copy and second submit.
  // 'raf': copy into a queue shown by requestAnimationFrame. 'immediate': no pacing at all (uncapped).
  const presentMode = opts.present || 'paced';
  // The display period: opts.hz when given (?gpupresent=paced120), else measured from requestAnimationFrame timestamps
  // (60 Hz until measured; ProMotion / 120-144 Hz screens get their own rate). The lower quartile of 32 intervals is used,
  // so callbacks a busy thread ran late (2x intervals) do not halve the rate; it snaps to a common refresh rate within 4%.
  // opts.fps (light preset: 30) paces the game at a whole fraction of the display rate: every 2nd vsync at 60 Hz, every 4th
  // at 120 Hz. A frame then has two vsyncs of budget, so a spike shorter than that never reaches the screen.
  // `period` stays the vsync period (the grid every slot snaps to); `step` is the spacing between released frames.
  // At 30 fps and below the divisor rounds up, so the cap is never exceeded (100 Hz: 25 fps, not 33).
  // opts.adaptFps (light preset without ?fps=): starts at opts.fps and goes to 60 while the measured frames fit (paceGovern below).
  let paceCap = 0;                                // the governor's cap; 0: opts.fps rules
  const paceDiv = (hz, cap = paceCap || opts.fps) => cap > 0 ? Math.max(1, (cap <= 30 ? Math.ceil : Math.round)(hz / cap)) : 1;
  let period = 1000 / (opts.hz || 60), step = period * paceDiv(opts.hz || 60), vsyncT = 0, pacePerV = 0;
  const paceJudder = globalThis.RN_JUDDER = { vsyncs: 0, repeats: 0, drops: 0 };
  if (presentMode === 'paced' && !opts.hz && typeof requestAnimationFrame === 'function') {
    const iv = [];
    let last = 0;
    const tick = t => {
      if (last && t > last) iv.push(t - last);
      // Live judder meter: per display interval, 0 Presents = repeat, >= 2 = drop (one never shown).
      if (pacePerV === 0 && pacePres && t - pacePres < 100) paceJudder.repeats++; else if (pacePerV > 1) paceJudder.drops += pacePerV - 1;
      if (paceHdr) { Atomics.store(paceHdr, 2, paceJudder.repeats); Atomics.store(paceHdr, 3, paceJudder.drops); }   // the page reads what the screen did, not only how often the game submitted
      paceJudder.vsyncs++; pacePerV = 0;
      if (!jitOn) Atomics.store(M.HEAP32, box + B_PERIOD, Math.round(period * 1000));
      last = t; vsyncT = t;                       // rAF timestamp = start of this display frame: the PLL phase reference
      if (feelOn && feelTimelineOn) {
        if (feelRafs.length >= 2400) feelRafs.shift();
        feelRafs.push([+feelNow().toFixed(3), +(t + feelOffset).toFixed(3), paceDues.length, pacePerV]);
      }
      if (paceHeld && t >= paceHeld.at - period / 2) drawHeld();
      paceRun(Math.max(t, performance.now()), true); // release due slot directly at hardware vsync (0 setTimeout jitter)
      if (iv.length === 32) {
        iv.sort((x, y) => x - y);
        const q = iv[12], hz = 1000 / q;
        const snap = [60, 75, 90, 100, 120, 144, 165, 240].find(r => Math.abs(hz - r) / r < 0.08);
        if (hz > 30) {
          // Never down-rate below 60 Hz due to transient rAF jitter (e.g. WebKit/headless): only step up for >68 Hz ProMotion/HRR displays.
          const targetHz = hz < 68 ? 60 : (snap || hz);
          const next = 1000 / targetHz;
          if (Math.abs(next - period) > 0.25) report(`gpu.js: paced to the display, ${(1000 / next).toFixed(1)} Hz`);
          period = next;
          step = next * paceDiv(targetHz);
        }
        iv.length = 0;
      }
      if (!lost && paceRafOn) requestAnimationFrame(tick);
    };
    requestAnimationFrame(tick);
  }
  let paceDue = 0;
  const paceDues = [];                            // display slots of frames drawn but not yet released to the guest
  // Backpressure (from SR3-RE e421ab9): cap submitted frames in flight on the GPU so slow or thermally throttled GPUs
  // cannot pile up unbounded frames in driver queues (cuts GPU RAM, heat, lag, and TDR/device-lost pressure).
  const FRAMES_AHEAD = Math.max(1, (opts.framesAhead | 0) || 2);
  let gpuSent = 0, gpuFinished = 0;
  const gpuBehind = () => opts.gpuBackpressure !== false && (gpuSent - gpuFinished) >= FRAMES_AHEAD;
  const trackGpuSubmit = () => {
    const n = ++gpuSent;
    const fin = () => {
      if (n > gpuFinished) gpuFinished = n;
      if (presentMode === 'paced') paceRun();
    };
    device.queue.onSubmittedWorkDone().then(fin, fin);
  };
  // Phase lock (PLL): snap every display slot to the rAF vsync grid + offset so the guest's next Present lands
  // mid-interval (+-period/2 tolerance against compositor latch jitter). Free-runs when rAF is stale or opts.pll===false.
  const jitOn = !!opts.jit && presentMode === 'paced';
  const jitMargin = Number.isFinite(opts.jitMargin) ? opts.jitMargin : 3.0;
  const jitGpuQ = [], jitGuestQ = [];
  let jitLead = opts.aa === '0' ? 14.0 : 25.5;
  let jitLastGuestP90 = 0, jitLastGpuP85 = 0;
  const jitQuantile = (arr, q) => {
    const s = arr.slice().sort((a, b) => a - b);
    return s[Math.min(s.length - 1, Math.floor(s.length * q))];
  };
  let paceRel = 0, pacePres = 0, paceWork = period / 2, pacePhi = 0;
  const jitCatch = jitOn, jitStat = { onSlot: 0, late: 0, skipped: 0 };
  const paceGrid = (t, up) => {
    if (opts.pll === false || !vsyncT || performance.now() - vsyncT > (jitOn ? 60 : 4) * period) return t;
    const k = (t - vsyncT - pacePhi) / period;
    return vsyncT + pacePhi + (up ? Math.ceil(k - 1e-3) : Math.round(k)) * period;
  };
  // PACE-DECIDE (tools/gpu/pace_sim.mjs runs this function)
  // Deadline slot for a JIT frame that finished at `now`. `up` is the next grid slot, `lead` the release-to-vsync time the
  // grid phase really gives, g50/p50 the median guest and GPU times. A frame that ran past its slot used to sleep to the
  // next one (17 ms of work = 33 ms on screen), though lead already pays for p90 jitter: if a median frame released now still
  // makes the vsync of the missed slot, take that slot. One slot per vsync still holds, and input is sampled later, not earlier.
  // Guest slower than the display (g50 > period): slots cannot be met at all, so any unused slot is taken at once.
  function jitSlot(now, up, lastSlot, period, lead, g50, p50, step = period) {
    const s = up - period;
    if (s <= lastSlot + step - 0.5 * period) return up;             // that slot is too close to the last released frame
    return (g50 > step || now - s + g50 + p50 + 1 <= lead) ? s : up;
  }
  // Vsyncs after its release at which a frame is drawn when step > period (30 fps preset). A frame takes the screen at the
  // first vsync after it is done, so frames of 14 and 18 ms released 33.3 ms apart showed 16.7 / 50 ms apart: the releases
  // were even, the picture was not. Every frame now waits for the vsync the slowest of the last 64 needed (`ready`:
  // release to GPU done, ms). 0 when they all make the first vsync, and always 0 at step == period.
  function holdVsyncs(ready, period, step) {
    return ready.length < 8 ? 0 : Math.min(Math.round(step / period) - 1, Math.floor((Math.max(...ready) + 1.5) / period));
  }
  // Light preset: 30 fps is where it starts, not where it stays. `g` is the governor's state, called once per Present in play.
  // Up: a trial. At 30 fps the computer lowers its clocks and the same work looks up to twice as long, so the medians of 120 frames
  // (guest work; release to GPU done) rule it out only when even half of them misses 60. Down: over 5 % late frames in two windows of
  // 120 running, or 25 late in one, at once; the first second of a trial does not count, the clocks are still rising. Every fall doubles
  // the wait before the next try (10 s to 5 min), so a computer that cannot hold 60 settles at an even 30. Returns the new cap or 0.
  function paceGovern(g, now, gap, guestMs, readyMs) {
    if (!(gap > 0 && gap < 250)) { g.a.length = g.b.length = g.n = g.late = g.bad = g.fast = 0; g.ahead &&= g.cap === 30; return 0; }   // a load, not play
    if (g.cap === 60) {
      g.n++; if (gap > g.slot * 1.5) g.late++;
      // Seven misses already exceed the 5% budget. Before halving the rate, let a long
      // frame borrow time from its neighbours. Give the slot back on a quiet stretch.
      if (g.canQueue && !g.ahead && g.late > 6) {
        g.ahead = true; g.n = g.late = g.bad = g.fast = 0;
        return 0;
      }
      if (g.ahead && guestMs < g.slot * 0.75) g.fast++;
      if (now - g.since < 1000) { if (g.ahead || !g.canQueue) g.n = g.late = g.fast = 0; return 0; }
      if (g.n < 120 && !(g.late > 24)) return 0;
      if (g.fast >= 114 && !g.late) g.ahead = false;
      g.fast = 0;
      const share = g.late / g.n; g.n = g.late = 0;
      g.bad = share > 0.05 ? g.bad + 1 : 0;
      if (g.bad < 2 && share <= 0.2) { if (now - g.since > 60000) g.rest = 10000; return 0; }
      g.ahead = !!g.reserve; g.cap = 30; g.bad = 0; g.next = now + g.rest; g.rest = Math.min(g.rest * 2, 300000); g.a.length = g.b.length = 0;
      return 30;
    }
    // At 30: a picture kept in reserve. The game may start a frame while the last one is being drawn, not when it is shown, so a frame has two
    // steps to be ready instead of one and a slow one never reaches the screen. It costs one step of input lag, so only a computer that missed
    // two refreshes in 600 frames keeps it, until a long stretch (`keep` frames, longer every time) would have missed fewer without it.
    // That computer also stops drawing pictures between steps (`noMid`), which cost its processor a third of the step, until it has the room.
    if (g.canQueue) {
      if (!g.ahead && gap > g.slot * 2.5) g.miss = (g.miss || 0) + 1;
      g.seen30 = (g.seen30 || 0) + 1; g.hot = (g.hot || 0) + (guestMs > g.slot * 1.8); g.warm = (g.warm || 0) + (guestMs > g.slot * 1.2);
      const again = () => { g.seen30 = g.miss = g.hot = g.warm = 0; };
      if (!g.ahead && g.miss > 1) { g.ahead = g.reserve = g.noMid = true; again(); }
      else if (g.ahead || g.noMid) {
        if (g.hot > (g.keep ||= 1800) / 600) again();
        else if (g.seen30 >= g.keep) { g.ahead = g.reserve = false; g.noMid = g.warm > g.keep / 20; again(); g.keep = Math.min(g.keep * 2, 18000); }
      } else if (g.seen30 >= 600) again();
    }
    g.a.push(guestMs); g.b.push(readyMs);
    if (g.a.length < 120) return 0;
    const mid = v => v.slice().sort((x, y) => x - y)[60], a = mid(g.a), b = mid(g.b), fits = a < g.slot * 1.9 && b < g.slot * 3;
    g.seen = [+a.toFixed(1), +b.toFixed(1)];
    g.a.length = g.b.length = 0;
    if (!fits || g.reserve || now < g.next) return 0;      // a computer that misses 30 does not try 60
    g.cap = 60; g.since = now; g.n = g.late = g.bad = 0; g.ahead = false;
    return 60;
  }
  // PACE-DECIDE-END
  const gov = opts.adaptFps && presentMode !== 'immediate' && !jitOn ? { canQueue: presentMode === 'raf' && opts.queueTrial, ahead: false, fast: 0, cap: 30, slot: 0, n: 0, late: 0, bad: 0, since: 0, next: 0, rest: 10000, a: [], b: [], seen: null } : null;
  // One Present in play: lets the governor move the cap (both modes that wait for the screen).
  const governPace = (now, playing, guestMs) => {
    if (gov && playing) {
      const hz = 1000 / period;
      gov.slot = period * Math.max(1, Math.round(hz / 60));
      const cap = paceGovern(gov, now, pacePres ? now - pacePres : 0, guestMs, readyQ.length ? readyQ[readyQ.length - 1] : 99);
      if (cap || gov.seen !== gov.told) globalThis.rnRumPace?.(gov.cap, gov.told = gov.seen, !!cap, +!!gov.ahead + 2 * !!gov.noMid);
      if (cap) {
        paceCap = cap; step = period * paceDiv(hz); readyQ.length = 0;
        report(`gpu.js: light preset paced at ${cap} fps`);
      }
    }
    pacePres = now;
  };
  let govDraws = 0;                               // draws of this frame in packets before the one that presents
  const readyQ = [];
  const drawHeld = () => { const f = paceHeld; paceHeld = null; if (f && !lost && !stopped) f.draw(); };
  const paceRun = (nowArg, fromRaf) => {
    if (lost || stopped) return;
    const now = nowArg || performance.now();
    const rafDirect = fromRaf && pacePhi === 0;
    const tol = rafDirect ? 2.5 : (jitOn ? 0.6 : 0.5);
    let released = false;
    while (paceDues.length && paceDues[0] <= now + tol) {
      if (gpuBehind()) { cumStats.gpuBackpressureHolds = (cumStats.gpuBackpressureHolds || 0) + 1; break; }
      if (paceHeld) drawHeld();                   // no rAF came: before the guest draws over the back buffer
      paceDues.shift(); paceRel = now; shown(); released = true;
      if (feelOn) {
        const sr = feelPacedFifo.shift();
        if (sr) {
          sr.t_shown = +feelNow().toFixed(3);
          sr.shownFromRaf = !!fromRaf;
          sr.t_raf = fromRaf ? +(nowArg + feelOffset).toFixed(3) : 0;
        }
      }
      if (rafDirect) break; // at most 1 release per vsync tick: prevents post-spike frame bursts
    }
    if (released && paceTimer) { clearTimeout(paceTimer); paceTimer = 0; }
    if (paceDues.length && !paceTimer && !gpuBehind()) {
      const rafLive = opts.pll !== false && pacePhi === 0 && vsyncT && now - vsyncT < 2 * period;
      const delay = Math.max(rafLive ? 4 : 0, paceDues[0] - now + (rafLive ? 4 : 0));
      paceTimer = setTimeout(() => { paceTimer = 0; paceRun(); }, delay);
    }
  };
  const feelOn = !!opts.feel;
  const feelOffset = opts.pageTimeOrigin ? (performance.timeOrigin - opts.pageTimeOrigin) : 0;
  const feelNow = () => performance.now() + feelOffset;
  let feelStampOn = feelOn, feelCapOn = false, feelTimelineOn = feelOn;
  let feelJudder0 = null;
  const feelFrames = [], feelPixelDiffs = [], feelRafs = [], feelPacedFifo = [], feelRafFifo = [], feelCapPool = [];
  let feelCapAlloc = 0, feelCapChain = Promise.resolve(), feelPrevSmall = null, feelPrevCenter = null;
  let feelSmallTex = null, feelSmallView = null, feelStampBuf = null, feelStampBind = null, feelStampPipe = null;
  const feelStampU32 = new Uint32Array(4);
  if (feelOn) {
    feelSmallTex = device.createTexture({ size: [160, 90], format: screenFormat, usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC });
    feelSmallView = feelSmallTex.createView();
    const stMod = device.createShaderModule({ code: `
      struct F { frameNo: u32, bitW: u32, p2: u32, p3: u32 };
      @group(0) @binding(0) var<uniform> f: F;
      @vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
        let q = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
        return vec4f(q * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
      }
      @fragment fn fs(@builtin(position) pos: vec4f) -> @location(0) vec4f {
        let bit = u32(pos.x) / max(1u, f.bitW);
        var v = 0u;
        if (bit == 0u || bit == 22u) { v = 1u; }
        else if (bit >= 2u && bit < 22u) { v = (f.frameNo >> (bit - 2u)) & 1u; }
        let c = select(0.0, 1.0, v != 0u);
        return vec4f(c, c, c, 1.0);
      }` });
    const stBgl = device.createBindGroupLayout({ entries: [{ binding: 0, visibility: GPUShaderStage.FRAGMENT, buffer: { type: 'uniform', minBindingSize: 16 } }] });
    feelStampBuf = device.createBuffer({ size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
    feelStampBind = device.createBindGroup({ layout: stBgl, entries: [{ binding: 0, resource: { buffer: feelStampBuf } }] });
    feelStampPipe = device.createRenderPipeline({
      layout: device.createPipelineLayout({ bindGroupLayouts: [stBgl] }),
      vertex: { module: stMod, entryPoint: 'vs' },
      fragment: { module: stMod, entryPoint: 'fs', targets: [{ format: screenFormat }] },
    });
  }
  function feelPushFrame(rec) {
    if (feelFrames.length >= 2400) feelFrames.shift();
    feelFrames.push(rec);
  }
  function feelAnalyzeCapture(buf, presId, hasCenter) {
    const p = onLoss.wait(buf.mapAsync(GPUMapMode.READ).then(() => true, () => false));
    feelCapChain = feelCapChain.then(async () => {
      const ok = await p;
      if (!ok || lost) { try { buf.destroy(); } catch {} return; }
      const u8 = new Uint8Array(buf.getMappedRange());
      const small = new Uint8Array(160 * 90);
      for (let y = 0; y < 90; y++) {
        const row = y * 768;
        for (let x = 0; x < 160; x++) {
          const o = row + x * 4;
          small[y * 160 + x] = (u8[o] * 29 + u8[o + 1] * 150 + u8[o + 2] * 77) >> 8;
        }
      }
      let center = null;
      if (hasCenter) {
        center = new Uint8Array(64 * 64);
        for (let y = 0; y < 64; y++) {
          const row = 69120 + y * 256;
          for (let x = 0; x < 64; x++) {
            const o = row + x * 4;
            center[y * 64 + x] = (u8[o] * 29 + u8[o + 1] * 150 + u8[o + 2] * 77) >> 8;
          }
        }
      }
      buf.unmap();
      if (feelCapPool.length < 16) feelCapPool.push(buf);
      else buf.destroy();

      let worldMad = 0, worldMax = 0, worldChg = 0, worldMean = 0;
      let hudMad = 0, hudMax = 0, hudMean = 0;
      let centerMad = 0, centerMax = 0, centerChg = 0, panDx = 0;
      let wN = 0, hN = 0;
      for (let y = 8; y < 74; y++) {
        for (let x = 12; x < 148; x++) {
          const idx = y * 160 + x, v = small[idx];
          worldMean += v; wN++;
          if (feelPrevSmall) {
            const d = Math.abs(v - feelPrevSmall[idx]);
            worldMad += d;
            if (d > worldMax) worldMax = d;
            if (d >= 3) worldChg++;
          }
        }
      }
      for (let y = 75; y < 88; y++) {
        for (let x = 124; x < 156; x++) {
          const idx = y * 160 + x, v = small[idx];
          hudMean += v; hN++;
          if (feelPrevSmall) {
            const d = Math.abs(v - feelPrevSmall[idx]);
            hudMad += d;
            if (d > hudMax) hudMax = d;
          }
        }
      }
      if (feelPrevSmall) {
        // Estimate horizontal camera pan (dx in 160x90 pixels) on middle band y=24..58
        let bestDx = 0, bestSad = 1e12;
        for (let s = -10; s <= 10; s++) {
          let sad = 0, cnt = 0;
          for (let y = 24; y < 58; y++) {
            for (let x = 22; x < 138; x++) {
              sad += Math.abs(small[y * 160 + x] - feelPrevSmall[y * 160 + x - s]);
              cnt++;
            }
          }
          if (sad < bestSad) { bestSad = sad; bestDx = s; }
        }
        panDx = bestDx;
      }
      if (center && feelPrevCenter) {
        for (let i = 0; i < 4096; i++) {
          const d = Math.abs(center[i] - feelPrevCenter[i]);
          centerMad += d;
          if (d > centerMax) centerMax = d;
          if (d >= 3) centerChg++;
        }
      }
      feelPrevSmall = small;
      if (center) feelPrevCenter = center;
      if (feelPixelDiffs.length >= 2400) feelPixelDiffs.shift();
      feelPixelDiffs.push({
        presId,
        worldMean: +(worldMean / wN).toFixed(2),
        worldMad: +(worldMad / wN).toFixed(3),
        worldMax,
        worldChg: +(worldChg / wN).toFixed(4),
        centerMad: +(centerMad / 4096).toFixed(3),
        centerMax,
        centerChg: +(centerChg / 4096).toFixed(4),
        hudMean: +(hudMean / hN).toFixed(2),
        hudMad: +(hudMad / hN).toFixed(3),
        hudMax,
        panDx,
      });
    }).catch(() => {});
  }

  let firstFrame = !!onFirst, lastQ = null;
  // The last frame shown, as RGBA rows (tools/gpu/bench_run.js screenshots, also from a worker).
  async function capture() {
    const q = lastQ;
    if (!q) return null;
    const row = (q.w * 4 + 255) & ~255, buf = device.createBuffer({ size: row * q.h, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
    const e = device.createCommandEncoder();
    e.copyTextureToBuffer({ texture: q.tex }, { buffer: buf, bytesPerRow: row }, [q.w, q.h]);
    device.queue.submit([e.finish()]);
    const ok = await onLoss.wait(buf.mapAsync(GPUMapMode.READ).then(() => true, () => false));
    if (!ok || lost) { try { buf.destroy(); } catch {} return null; }
    const src = new Uint8Array(buf.getMappedRange()), rgba = new Uint8ClampedArray(q.w * q.h * 4);
    for (let y = 0; y < q.h; y++) for (let x = 0; x < q.w; x++) {
      const i = y * row + 4 * x, o = 4 * (y * q.w + x);
      rgba[o] = src[i + 2]; rgba[o + 1] = src[i + 1]; rgba[o + 2] = src[i]; rgba[o + 3] = 255;
    }
    buf.destroy();
    return { w: q.w, h: q.h, rgba };
  }
  const shown = () => { if (lost) return; Atomics.add(M.HEAP32, box + B_SHOWN, 1); ringNotify(M.HEAP32, box, B_SHOWN); };
  const queueTex = (w, h) => {
    for (let k = freeQ.length - 1; k >= 0; k--) if (freeQ[k].w !== w || freeQ[k].h !== h) freeQ.splice(k, 1)[0].tex.destroy();
    if (freeQ.length) return freeQ.pop();
    const tex = device.createTexture({ size: [w, h], format: 'bgra8unorm', usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC });
    return { w, h, tex, bind: device.createBindGroup({ layout: screenBgl,
      entries: [{ binding: 0, resource: tex.createView() }, { binding: 1, resource: lut.createView() }, { binding: 2, resource: screenSampler }] }) };
  };
  function feelAfterScreen(e, rtTex, screenBind, w, th, presId) {
    let capBuf = null, capHasCenter = false;
    if (feelOn && feelCapOn && (feelCapPool.length || feelCapAlloc < 16)) {
      const p = e.beginRenderPass({ colorAttachments: [{ view: feelSmallView, loadOp: 'clear', storeOp: 'store' }] });
      p.setPipeline(downPipe); p.setBindGroup(0, screenBind); p.draw(3); p.end();
      capBuf = feelCapPool.pop() || (feelCapAlloc++, device.createBuffer({ size: 86016, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST }));
      e.copyTextureToBuffer({ texture: feelSmallTex }, { buffer: capBuf, offset: 0, bytesPerRow: 768 }, [160, 90]);
      if (rtTex && w >= 64 && th >= 64) {
        e.copyTextureToBuffer({ texture: rtTex, origin: [(w >> 1) - 32, (th >> 1) - 32, 0] }, { buffer: capBuf, offset: 69120, bytesPerRow: 256 }, [64, 64]);
        capHasCenter = true;
      }
    }
    if (feelOn && feelStampOn && feelStampPipe) {
      const bitW = Math.max(2, Math.min(8, Math.floor(canvas.width / 24)));
      feelStampU32[0] = presId >>> 0;
      feelStampU32[1] = bitW >>> 0;
      device.queue.writeBuffer(feelStampBuf, 0, feelStampU32);
      const p = e.beginRenderPass({ colorAttachments: [{ view: ctx.getCurrentTexture().createView(), loadOp: 'load', storeOp: 'store' }] });
      p.setPipeline(feelStampPipe);
      p.setBindGroup(0, feelStampBind);
      p.setViewport(0, 0, 24 * bitW, 12, 0, 1);
      p.setScissorRect(0, 0, 24 * bitW, 12);
      p.draw(3);
      p.end();
    }
    return { capBuf, capHasCenter, presId };
  }
  function feelFinishSubmit(capInfo, feelRec) {
    const tSubPerf = (jitOn || (feelRec && feelCapOn)) ? performance.now() : 0;
    if (feelRec) feelRec.t_submit = +feelNow().toFixed(3);
    if (jitOn || (feelRec && feelCapOn)) {
      device.queue.onSubmittedWorkDone().then(() => {
        if (lost) return;
        const tDonePerf = performance.now();
        if (feelRec && feelCapOn) feelRec.t_gpu_done = +(tDonePerf + feelOffset).toFixed(3);
        if (jitOn) {
          const dt = tDonePerf - tSubPerf;
          if (dt > 0.1 && dt < 60) {
            jitGpuQ.push(dt);
            if (jitGpuQ.length > 32) jitGpuQ.shift();
          }
        }
      }, () => {});
    }
    if (capInfo?.capBuf) feelAnalyzeCapture(capInfo.capBuf, capInfo.presId, capInfo.capHasCenter);
  }
  function presentDirect(rt, w, th, held, feelRec, suppress = false) {
    setGameAspect(w, th);
    syncCanvasSize(w, th);
    let capInfo = null;
    if (!suppress) {
      // The canvas copy goes in a submit of its own. WebGPU drops a whole command buffer for one invalid command; with the copy
      // in it the canvas came out black (players: "the whole screen flickers black"). Alone, a lost frame repeats the last picture.
      flushEnc();
      if (!aaOn && gammaId && canvas.width === w && canvas.height === th && rt.fmt === screenFormat) {
        enc().copyTextureToTexture({ texture: rt.tex }, { texture: ctx.getCurrentTexture() }, [w, th]);
      } else {
        if (!rt.screenBind) {
          rt.screenBind = device.createBindGroup({ layout: screenBgl,
            entries: [{ binding: 0, resource: targetView(rt, 0, 0) }, { binding: 1, resource: lut.createView() }, { binding: 2, resource: screenSampler }] });
        }
        drawScreen(enc(), rt.screenBind, w, th, null);
      }
      if (feelOn) {
        if (!rt.screenBind) {
          rt.screenBind = device.createBindGroup({ layout: screenBgl,
            entries: [{ binding: 0, resource: targetView(rt, 0, 0) }, { binding: 1, resource: lut.createView() }, { binding: 2, resource: screenSampler }] });
        }
        capInfo = feelAfterScreen(enc(), rt.fmt === 'bgra8unorm' ? rt.tex : null, rt.screenBind, w, th, (feelRec?.presId ?? frameNo + 1) >>> 0);
      }
    }
    const curTotDraws = (cumStats.bundleDraws || 0) + (cumStats.directDraws || 0);
    const frameDraws = curTotDraws - prevDraws;
    prevDraws = curTotDraws;
    if (feelRec) feelRec.draws = frameDraws;
    flushEnc();
    if (held && !suppress) trackGpuSubmit();
    finishQueries();
    feelFinishSubmit(capInfo, feelRec);
    recordPace();
    pacePerV++;
    if (!suppress) {
      lastQ = { w, h: th, tex: rt.tex };
      if (firstFrame) { firstFrame = false; onFirst(); pcPump(); guessScene(); }
    }
    if (!held) shown();
  }
  const raf = typeof requestAnimationFrame === 'function' ? requestAnimationFrame : fn => setTimeout(fn, 16);
  let rafSince = 1e9, rafLast = 0; const rafIv = [];
  // The host waits for one Present. A step (its one picture, or the halfway picture of a step drawn twice) is acknowledged exactly once:
  // when it leaves the queue, or earlier, while a picture is kept in reserve (gov.ahead), as soon as it is the only step waiting. The mark
  // stays with the step, so turning the reserve on or off in between can neither lose an answer nor give two.
  function ackStep(q) { q.acked = true; paceRel = performance.now(); shown(); }
  // With the reserve on and nothing waiting to be shown, the game may go on while this packet is still being drawn: its render thread and this
  // worker then work side by side instead of taking turns (4.6 + 3.5 ms of every frame on an M4). `early` marks the step that was answered so.
  let early = false, relAt = 0;
  function ackEarly(h, i, end) {
    const cameAt = performance.now(); relAt = paceRel;
    if (!gov?.ahead || early || !lastPlaying || shownQ.some(q => !q.second)) return;
    let n = 0; for (; i < end; i += 1 + (h[i] >>> 8)) if ((h[i] & 255) === GPU_PRESENT) n++;
    if (n === 1) { early = true; asked.shown++; paceRel = cameAt; shown(); }
  }
  let lastPlaying = false;
  function releaseHead() {
    if (!gov?.ahead) return;
    let head = null;
    for (const q of shownQ) if (!q.second) { if (head) return; head = q; }
    if (head?.playing && !head.acked) ackStep(head);
  }
  // The GPU draws every step twice; when one picture takes it more than most of a refresh, the second would cost a late one: once a step again, and a new try later.
  function midLoad() {
    const t0 = performance.now();
    device.queue.onSubmittedWorkDone().then(() => {
      T.gms.push(performance.now() - t0); if (T.gms.length < 40) return;
      const g = T.gms.sort((a, b) => a - b)[24]; T.gms = []; cumStats.midGpuMs = +g.toFixed(1);
      if (g > 0.85 * period) { T.off = performance.now() + T.rest; T.rest = Math.min(2 * T.rest, 300000); report(`gpu.js: one picture a step for a while (GPU ${g.toFixed(1)} ms)`); } else T.rest = 10000;
    }, () => {});
  }
  function retireHead(q) {
    if (q.second) { if (T.q === q) playTape(); freeQ.push(q); return; }          // its step was acknowledged with the first picture
    if (!q.hold) freeQ.push(q);
    if (!q.acked) ackStep(q);
    q.acked = false;                             // the texture comes back as another step
    releaseHead();
  }
  function showQueued(t = performance.now()) {
    if (lost) return;
    raf(showQueued);
    // A cap below the display rate (light preset) shows a frame every `step / period` refreshes, counted, not timed.
    const n = Math.max(1, Math.round(step / period)), slow = rafLast && t - rafLast > 1.5 * period ? Math.round((t - rafLast) / period) : 1;
    if (rafLast && t > rafLast && rafIv.push(t - rafLast) === 32) {
      const hz = 1000 / rafIv.sort((x, y) => x - y)[12], snap = [75, 90, 100, 120, 144, 165, 240].find(v => Math.abs(hz - v) / v < 0.08);
      if (hz > 30 && !opts.hz) { const to = hz < 68 ? 60 : (snap || hz); period = 1000 / to; step = period * paceDiv(to); }
      rafIv.length = 0;
    }
    Atomics.store(M.HEAP32, box + B_PERIOD, Math.round(period * 1000));   // the game's frame clock follows this beat (host/win32.c frame_clock)
    rafLast = t; rafSince += slow;
    if (shownQ[0]?.mid) {
      if (rafSince < n - (n >> 1)) return;
      if (rafSince >= n && shownQ[1]?.second) { retireHead(shownQ.shift()); cumStats.midDropped = (cumStats.midDropped || 0) + 1; if (feelOn) { const dr = feelRafFifo.shift(); if (dr) { dr.dropped = true; dr.t_shown = +feelNow().toFixed(3); } } }
    } else if (rafSince < n) return;
    if (shownQ.length && gpuBehind()) { cumStats.gpuBackpressureHolds = (cumStats.gpuBackpressureHolds || 0) + 1; return; }
    const q = shownQ.shift();
    if (q && !q.mid) rafSince = 0;
    if (q?.second && T.q === q) playTape();
    if (!q) {                                     // a refresh with nothing new: the player sees the last picture again
      if (RN_PACE.last && performance.now() - RN_PACE.last < 250) { paceJudder.repeats++; if (paceHdr) Atomics.store(paceHdr, 2, paceJudder.repeats); }
      return;
    }
    try {
      syncCanvasSize(q.w, q.h);
      if (!q.hold) {
        const e = device.createCommandEncoder();
        drawScreen(e, q.bind, q.w, q.h);
        const rr = feelOn ? feelRafFifo.shift() : null;
        const capInfo = feelOn ? feelAfterScreen(e, q.tex, q.bind, q.w, q.h, rr ? rr.presId : ((frameNo + 1) >>> 0)) : null;
        device.queue.submit([e.finish()]);
        trackGpuSubmit();
        if (rr) { rr.t_shown = +feelNow().toFixed(3); rr.t_raf = rr.t_shown; rr.shownFromRaf = true; }
        if (feelOn) feelFinishSubmit(capInfo, rr);
        lastQ = q;
        if (q.ready) { q.ready = false; notifySettle({ state: 'ready', pending: 0 }); }
        if (firstFrame) { firstFrame = false; onFirst(); pcPump(); guessScene(); }
      } else if (feelOn) {
        const rr = feelRafFifo.shift();
        if (rr) { rr.dropped = true; rr.t_shown = +feelNow().toFixed(3); }
      }
      recordPace();
      if (gov && !q.mid) governPace(t, q.playing, q.guestMs);
      if (q.mid) { cumStats.midShown = (cumStats.midShown || 0) + 1; playTape(); }
    } finally { retireHead(q); }
  }
  if (presentMode === 'raf') {
    raf(showQueued);
    // A hidden page has no animation frames: frames older than 250 ms are dropped so the game goes on.
    let lastRaf = performance.now();
    (function tick() { lastRaf = performance.now(); if (!lost && !stopped) raf(tick); })();
    rafTimer = setInterval(() => { if (!lost && !stopped && performance.now() - lastRaf > 250 && shownQ.length) { retireHead(shownQ.shift()); } }, 100);
  }

  // Software BC1/BC2/BC3 -> RGBA8 decoder, used only when the adapter lacks 'texture-compression-bc' (e.g. iOS Safari).
  // One grow-only scratch: a fresh w*h*d*4 array per upload (16 MB for a 2048x2048 level) outran the garbage collector on a
  // phone-class run and charged ~1 GB of WebContent; writeTexture copies out of it before returning, so it is reused.
  let bcScratch = new Uint8Array(1 << 20);
  function decodeBc(gf, src, off, bpr, w, h, d) {
    const need = w * h * d * 4;
    if (bcScratch.length < need) bcScratch = new Uint8Array(Math.max(need, bcScratch.length * 2));
    const out = bcScratch.subarray(0, need), bx = Math.ceil(w / 4), by = Math.ceil(h / 4), bsz = gf === 1 ? 8 : 16;
    const c = new Uint8Array(16), al = new Uint8Array(8);
    const rgb565 = (v, i) => { c[i] = ((v >> 11) & 31) * 255 / 31 | 0; c[i + 1] = ((v >> 5) & 63) * 255 / 63 | 0; c[i + 2] = (v & 31) * 255 / 31 | 0; c[i + 3] = 255; };
    for (let z = 0; z < d; z++) for (let y = 0; y < by; y++) for (let x = 0; x < bx; x++) {
      let p = off + (z * by + y) * bpr + x * bsz;
      let aLo = 0, aHi = 0;
      if (gf === 2) { aLo = src[p] | src[p + 1] << 8 | src[p + 2] << 16 | src[p + 3] << 24; aHi = src[p + 4] | src[p + 5] << 8 | src[p + 6] << 16 | src[p + 7] << 24; p += 8; }
      else if (gf === 3) {
        al[0] = src[p]; al[1] = src[p + 1];
        if (al[0] > al[1]) { for (let k = 1; k <= 6; k++) al[k + 1] = ((7 - k) * al[0] + k * al[1]) / 7 | 0; }
        else { for (let k = 1; k <= 4; k++) al[k + 1] = ((5 - k) * al[0] + k * al[1]) / 5 | 0; al[6] = 0; al[7] = 255; }
        aLo = src[p + 2] | src[p + 3] << 8 | src[p + 4] << 16; aHi = src[p + 5] | src[p + 6] << 8 | src[p + 7] << 16; p += 8;
      }
      const c0 = src[p] | src[p + 1] << 8, c1 = src[p + 2] | src[p + 3] << 8;
      rgb565(c0, 0); rgb565(c1, 4);
      if (gf !== 1 || c0 > c1) {
        for (let k = 0; k < 3; k++) { c[8 + k] = (2 * c[k] + c[4 + k]) / 3 | 0; c[12 + k] = (c[k] + 2 * c[4 + k]) / 3 | 0; }
        c[11] = c[15] = 255;
      } else {
        for (let k = 0; k < 3; k++) { c[8 + k] = (c[k] + c[4 + k]) >> 1; c[12 + k] = 0; }
        c[11] = 255; c[15] = 0;
      }
      const bits = (src[p + 4] | src[p + 5] << 8 | src[p + 6] << 16 | src[p + 7] << 24) >>> 0;
      for (let py = 0; py < 4; py++) {
        const dy = y * 4 + py; if (dy >= h) break;
        for (let px = 0; px < 4; px++) {
          const dx = x * 4 + px; if (dx >= w) break;
          const idx = py * 4 + px, ci = ((bits >>> (2 * idx)) & 3) * 4, o = ((z * h + dy) * w + dx) * 4;
          out[o] = c[ci]; out[o + 1] = c[ci + 1]; out[o + 2] = c[ci + 2];
          if (gf === 2) { const nib = idx < 8 ? (aLo >>> (4 * idx)) & 15 : (aHi >>> (4 * (idx - 8))) & 15; out[o + 3] = nib * 17; }
          else if (gf === 3) { const ai = idx < 8 ? (aLo >>> (3 * idx)) & 7 : (aHi >>> (3 * (idx - 8))) & 7; out[o + 3] = al[ai]; }
          else out[o + 3] = c[ci + 3];
        }
      }
    }
    return out;
  }

  // ---- images -------------------------------------------------------------------------------------------
  function vramAccountAdd(bytes) {
    cumStats.vramLiveBytes += bytes; cumStats.vramTexLive++;
    if (cumStats.vramLiveBytes > cumStats.vramPeakBytes) cumStats.vramPeakBytes = cumStats.vramLiveBytes;
    if (cumStats.vramTexLive > cumStats.vramTexPeak) cumStats.vramTexPeak = cumStats.vramTexLive;
  }
  function vramAccountSub(bytes) {
    cumStats.vramLiveBytes -= bytes; cumStats.vramTexLive--;
  }
  // ---- Universal GPU eliminations + perf-only half-res SSAO ------------------------------------------------
  // Dynamic shader-fingerprinted SSAO (zero hardcoded D3D9/gpk IDs; works at 720p & 1080p across all chapters):
  // identity gamma elision, static _RainOrSnow VB/IB compaction, and (perf preset only) half-res SSAO + bilinear AO.
  const rnGfxPerf = opts.perf === true;
  const RN_SSAO_TMP = 18849001;
  let rnGfxSsaoId = 0, rnGfxSsaoScratchId = 0, rnGfxSsaoW = 0, rnGfxSsaoH = 0;
  function rnGfxInvalidateTexBinds(tid) {
    const ks = texBinds.get(tid);
    if (!ks) return;
    for (const bid of ks) {
      const be = bindArr[bid];
      if (!be) continue;
      be.evicted = true; be.ringVariants = null;
      rebuildBind(be);
    }
  }
  function rnGfxSsaoEnsureHalf(rtId) {
    const cur = resA[rtId];
    if (!cur || !cur.target || !cur.tex) return;
    const changedId = rnGfxSsaoId !== rtId;
    rnGfxSsaoId = rtId;
    if (cur.w >= 1280 && cur.h >= 720) {
      if (cur.used === ps_.encN || cur === ps_.rt || cur === ps_.ds) flushEnc();
      const hw = Math.max(1, cur.w >> 1), hh = Math.max(1, cur.h >> 1);
      cur.tex.destroy(); destroyedTextures++; vramAccountSub(cur.vramBytes);
      cur.sized?.forEach(d => { d.tex.destroy(); destroyedTextures++; });
      cur.sized = null;
      cur.w = hw; cur.h = hh;
      cur.vramBytes = estTexBytes(cur.w, cur.h, cur.d, cur.layers, cur.levels, cur.bpt, cur.bc);
      cur.tex = device.createTexture({ size: [cur.w, cur.h, cur.dim === '3d' ? cur.d : cur.layers], mipLevelCount: cur.levels,
        dimension: cur.dim === '3d' ? '3d' : '2d', format: cur.fmt, usage: cur.usage, viewFormats: cur.viewFormats || [] });
      createdTextures++; vramAccountAdd(cur.vramBytes);
      cur.tv0 = cur.tv0s = cur.sv0 = cur.sv1 = cur.sv0c = cur.sv1c = null;
      cur.views.clear(); cur.blitBinds = null; cur.screenBind = null; cur.gen++;
      rnGfxSsaoW = hw; rnGfxSsaoH = hh;
      rnGfxInvalidateTexBinds(rtId);
    } else {
      if (!rnGfxSsaoW) { rnGfxSsaoW = cur.w; rnGfxSsaoH = cur.h; }
      if (changedId) rnGfxInvalidateTexBinds(rtId);
    }
  }
  function rnGfxSsaoEnsureTemp(refRt) {
    const tw = rnGfxSsaoW || (refRt ? Math.max(1, refRt.w >> 1) : 640);
    const th = rnGfxSsaoH || (refRt ? Math.max(1, refRt.h >> 1) : 360);
    const cur = resA[RN_SSAO_TMP];
    if (!cur || cur.w !== tw || cur.h !== th) {
      newImage(RN_SSAO_TMP, { w: tw, h: th, gf: refRt ? refRt.gf : 0, target: 1 });
      rnGfxInvalidateTexBinds(RN_SSAO_TMP);
    }
  }
  function rnGfxSsaoPatchDraw(h, a) {
    if (!rnGfxPerf) return;
    const pe = pipeArr[h[a + X_PIPE]];
    if (!pe) return;
    if (pe.isSsaoGen) {
      rnGfxSsaoEnsureHalf(h[a + X_RT]);
    } else if (pe.isSsaoHBlur) {
      const scId = h[a + X_RT];
      if (scId && scId !== RN_SSAO_TMP) rnGfxSsaoScratchId = scId;
      rnGfxSsaoEnsureTemp(resA[rnGfxSsaoId] || resA[scId]);
      h[a + X_RT] = RN_SSAO_TMP;
    } else if (pe.isSsaoVBlur) {
      rnGfxSsaoEnsureHalf(h[a + X_RT]);
      rnGfxSsaoEnsureTemp(resA[rnGfxSsaoId]);
      const be = bindArr[h[a + X_BINDS]];
      if (be && be.stageWords && rnGfxSsaoScratchId && be._ssaoPatched !== rnGfxSsaoScratchId) {
        be._ssaoPatched = rnGfxSsaoScratchId;
        let hit = 0;
        for (let j = 0; j < be.stageWords.length; j += D_TEXN)
          if (be.stageWords[j] === rnGfxSsaoScratchId) { be.stageWords[j] = RN_SSAO_TMP; hit = 1; }
        if (hit) {
          if (be.tids) be.tids = be.tids.map(x => x === rnGfxSsaoScratchId ? RN_SSAO_TMP : x);
          if (be.imgs) be.imgs = be.imgs.map(im => im && im.id === rnGfxSsaoScratchId ? resA[RN_SSAO_TMP] : im);
          be.evicted = true; be.ringVariants = null;
          rebuildBind(be);
        }
      }
    }
  }
  function rnGfxSsaoClearSkip(h, a, i, end) {
    return rnGfxPerf && rnGfxSsaoScratchId && h[a] === rnGfxSsaoScratchId && (h[a + 2] & 1) && i < end && (h[i] & 255) === GPU_DRAW &&
      pipeArr[h[i + 1]] && pipeArr[h[i + 1]].isSsaoHBlur;
  }
  function rnGfxSsaoSamplerLin(w, t, cmp, unf, st) {
    return rnGfxPerf && rnGfxSsaoId && w[t + T_ID] === rnGfxSsaoId && st > 0 && !cmp;
  }
  // Identity gamma pass (PS17159 when up.pc[0] == (1,1,1)): swap RT contents and drop the draw.
  function rnGfxIsIdentityGammaDraw(h, f32, a, pe) {
    if (!pe || !pe.isGamma) return false;
    const up = h[a + X_UP];
    if (up === 0xffffffff) return false;
    const uw = curUniBase >>> 2;
    const off = pe.useDt ? (uw + (h[uw + (up >>> 2)] << 2)) : (uw + (up >>> 2));
    return f32[off] === 1.0 && f32[off + 1] === 1.0 && f32[off + 2] === 1.0;
  }
  function rnGfxSwapRt(s, d) {
    if (!s || !d || s === d || s.fmt !== d.fmt || s.w !== d.w || s.h !== d.h || !s.target || !d.target || s.levels !== 1 || d.levels !== 1 || s.layers !== 1 || d.layers !== 1) return false;
    if (ps_.pass) endPass();
    const swapF = ['tex', 'tv0', 'tv0s', 'sv0', 'sv1', 'sv0c', 'sv1c', 'views', 'blitBinds', 'screenBind'];
    for (let k = 0; k < swapF.length; k++) { const f = swapF[k], tmp = s[f]; s[f] = d[f]; d[f] = tmp; }
    s.gen++; d.gen++;
    if (lastBlit && (lastBlit.s === s || lastBlit.d === s || lastBlit.s === d || lastBlit.d === d)) lastBlit = null;
    const seenB = new Set();
    for (const tid of [s.id, d.id]) {
      const ks = texBinds.get(tid);
      if (ks) for (const bid of ks) {
        if (seenB.has(bid)) continue;
        seenB.add(bid);
        const be = bindArr[bid];
        if (!be || !be.stageWords || !be.rtTids) continue;
        be.bg = buildBindGroupForLayout(be.stageMask, be.stageWords, be.layoutK, 0, null);
        if (be.byBgl) { for (const av of be.byBgl.values()) evictBundlesFor(av.uid); be.byBgl.clear(); }
        be.uid = nextUid++; be.ringVariants = null; if (ps_.curBind === be) ps_.curBind = null;
      }
    }
    return true;
  }
  function rnGfxGammaSkip(h, f32, a) {
    const pe = pipeArr[h[a + X_PIPE]];
    if (!pe || !pe.isGamma || pe.blend || h[a + X_SRGB] || h[a + X_RTL] || !rnGfxIsIdentityGammaDraw(h, f32, a, pe)) return false;
    if (pe.scn !== scNo) scDrawn(pe);
    const be = bindArr[h[a + X_BINDS]];
    const srcId = be?.rtTids?.[0], dstId = h[a + X_RT];
    if (!srcId || !dstId || !rnGfxSwapRt(resA[srcId], resA[dstId])) return false;
    cumStats.gammaElided = (cumStats.gammaElided || 0) + 1;
    return true;
  }
  // Static _RainOrSnow VB/IB compaction: mirror small buffers on CPU, then rebuild the 168 sparse draws once into
  // one dense vertex + index buffer (87 KiB VB; index span 7,597,872 -> 10,560).
  const rnGfxCpuMir = new Map();
  const rnGfxSnow = { vbId: 0, ibId: 0, cVb: null, cIb: null, ranges: new Map(), built: false, totalSpanOrig: 0, totalSpanNew: 0, uniqVerts: 0, remappedDraws: 0 };
  function rnGfxSnowMirror(id, b, off, u8, blob, boff, n) {
    if (!opts.perf || rnGfxSnow.built || b.size > (1 << 20)) return;
    let m = rnGfxCpuMir.get(id);
    if (!m || m.length < b.size) { m = new Uint8Array(b.size); rnGfxCpuMir.set(id, m); }
    if (off + n <= m.length && blob + boff + n <= u8.length) m.set(u8.subarray(blob + boff, blob + boff + n), off);
  }
  function rnGfxSnowCompact(h, start, end) {
    if (!opts.perf) return;
    let snowList = null;
    for (let _i = start; _i < end;) {
      const _op = h[_i] & 255, _a = _i + 1;
      _i = _a + (h[_i] >>> 8);
      if (_op === GPU_DRAW) {
        const _pe = pipeArr[h[_a + X_PIPE]];
        if (_pe && _pe.isSnow && h[_a + X_IFMT] === 1 && h[_a + X_SMASK] === 1) (snowList ||= []).push(_a);
      }
    }
    if (!snowList) return;
    if (rnGfxSnow.built) {
      for (const _a of snowList) {
        const r = rnGfxSnow.ranges.get(h[_a + X_FIRST] + ':' + h[_a + X_COUNT]);
        if (r && h[_a + X_STREAM] === rnGfxSnow.vbId && h[_a + X_IB] === rnGfxSnow.ibId) {
          h[_a + X_STREAM] = 999901; h[_a + X_STREAM + 1] = 0;
          h[_a + X_IB] = 999902; h[_a + X_IOFF] = 0; h[_a + X_FIRST] = r.first; h[_a + X_BASEV] = 0;
          cumStats.snowDrawsRemapped = (cumStats.snowDrawsRemapped || 0) + 1;
        }
      }
      return;
    }
    if (snowList.length < 16) return;
    const vbId = h[snowList[0] + X_STREAM], ibId = h[snowList[0] + X_IB];
    const vbBytes = rnGfxCpuMir.get(vbId), ibBytes = rnGfxCpuMir.get(ibId);
    if (!vbBytes || !ibBytes) return;
    const vStride = 8;
    const ibU16 = new Uint16Array(ibBytes.buffer, ibBytes.byteOffset, ibBytes.byteLength >>> 1);
    const slices = new Map();
    for (const _a of snowList) {
      const k = h[_a + X_FIRST] + ':' + h[_a + X_COUNT];
      if (!slices.has(k)) slices.set(k, [h[_a + X_FIRST], h[_a + X_COUNT]]);
    }
    const remap = new Map(), newVerts = [];
    let newIdxTotal = 0;
    for (const [k, [first, count]] of slices) newIdxTotal += count;
    const newIdx = new Uint16Array((newIdxTotal + 1) & ~1);
    let cur = 0;
    for (const [k, [first, count]] of slices) {
      const start = cur;
      let mn = 0xffff, mx = 0, nmn = 0xffff, nmx = 0;
      for (let j = 0; j < count; j++) {
        const oldV = ibU16[first + j];
        if (oldV < mn) mn = oldV;
        if (oldV > mx) mx = oldV;
        let nv = remap.get(oldV);
        if (nv === undefined) { nv = newVerts.length; remap.set(oldV, nv); newVerts.push(oldV); }
        if (nv < nmn) nmn = nv;
        if (nv > nmx) nmx = nv;
        newIdx[cur++] = nv;
      }
      rnGfxSnow.ranges.set(k, { first: start, count, origSpan: mx - mn + 1, newSpan: nmx - nmn + 1 });
      rnGfxSnow.totalSpanOrig += mx - mn + 1;
      rnGfxSnow.totalSpanNew += nmx - nmn + 1;
    }
    const newVbBytes = new Uint8Array(newVerts.length * vStride);
    for (let j = 0; j < newVerts.length; j++) {
      const srcO = newVerts[j] * vStride;
      if (srcO + vStride <= vbBytes.length) newVbBytes.set(vbBytes.subarray(srcO, srcO + vStride), j * vStride);
    }
    rnGfxSnow.vbId = vbId; rnGfxSnow.ibId = ibId; rnGfxSnow.uniqVerts = newVerts.length;
    const cVb = device.createBuffer({ size: (newVbBytes.byteLength + 15) & ~15, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST });
    device.queue.writeBuffer(cVb, 0, newVbBytes);
    const cIb = device.createBuffer({ size: (newIdx.byteLength + 15) & ~15, usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST });
    device.queue.writeBuffer(cIb, 0, newIdx);
    rnGfxSnow.cVb = { buf: cVb, size: cVb.size, uid: nextUid++, dyn: 0, used: -1 };
    rnGfxSnow.cIb = { buf: cIb, size: cIb.size, uid: nextUid++, dyn: 0, used: -1 };
    bufsA[999901] = rnGfxSnow.cVb;
    bufsA[999902] = rnGfxSnow.cIb;
    rnGfxSnow.built = true;
    rnGfxCpuMir.clear();
    cumStats.snowCompactBuilt = 1;
    cumStats.snowUniqVerts = newVerts.length;
    cumStats.snowSpanOrig = rnGfxSnow.totalSpanOrig;
    cumStats.snowSpanNew = rnGfxSnow.totalSpanNew;
    for (const _a of snowList) {
      const r = rnGfxSnow.ranges.get(h[_a + X_FIRST] + ':' + h[_a + X_COUNT]);
      if (r && h[_a + X_STREAM] === rnGfxSnow.vbId && h[_a + X_IB] === rnGfxSnow.ibId) {
        h[_a + X_STREAM] = 999901; h[_a + X_STREAM + 1] = 0;
        h[_a + X_IB] = 999902; h[_a + X_IOFF] = 0; h[_a + X_FIRST] = r.first; h[_a + X_BASEV] = 0;
        cumStats.snowDrawsRemapped = (cumStats.snowDrawsRemapped || 0) + 1;
      }
    }
  }
  function newImage(id, o) {
    free(id);
    const f = GF[o.gf] || fail(`format ${o.gf}`);
    ownTexBc.set(id, !!f[2]);
    const img = { id, gf: o.gf, fmt: cfmt(f[0]), swz: cfmt(f[0]) !== f[0], bpt: f[1], bc: !!f[2], bcSw: 0, astc: false, astcTodo: 0, astcInit: null, etc: false, w: o.w, h: o.h, d: o.d || 1, levels: o.levels || 1,
      layers: o.layers || 1, dim: o.dim || '2d', views: new Map(), sv0: null, sv1: null, sv0c: null, sv1c: null, tv0: null, tv0s: null,
      used: 0, clear: new Map(), target: !!o.target, tex: null, pending: null,
      lastFrame: frameNo, vramBytes: 0, usage: 0, viewFormats: null, gen: 1, ring: null, stencilLive: false };
    if (!img.fmt) { res.set(id, img); return img; }    // D3DFMT_NULL: no color attachment
    // A BC volume texture also needs 'texture-compression-bc-sliced-3d' (absent on many D3D12/Vulkan/mobile adapters).
    // BC1 stays compressed as ASTC 4x4 (img.bc stays true: the same 4x4 block rules). Volumes, targets and sizes that are not whole
    // blocks (BC rounds those up and drops their mips) take the RGBA8 way below.
    if (useAstc && o.gf === 1 && img.dim === '2d' && !o.target && !(img.w % 4) && !(img.h % 4)) {
      img.astc = true; img.fmt = 'astc-4x4-unorm'; img.bpt = 16;
    } else if (etcConv && (o.gf === 2 || o.gf === 3) && img.dim === '2d' && !o.target && !(img.w % 4) && !(img.h % 4)) {
      img.etc = true; img.fmt = 'etc2-rgba8unorm'; img.bpt = 16;
      const se = cumStats.etc2 || (cumStats.etc2 = { n: 0, bytes: 0, rgba: 0, uploads: 0, upBytes: 0, ms: 0 });
      se.n++; se.bytes += estTexBytes(img.w, img.h, 1, img.layers, img.levels, 16, true); se.rgba += estTexBytes(img.w, img.h, 1, img.layers, img.levels, 4, false);
      note('etc2', 'texture-compression-bc unavailable: BC2/BC3 become ETC2-RGBA8 via GPU compute');
    } else if (img.bc && (img.w < 4 || img.h < 4 || !has('texture-compression-bc') || (img.dim === '3d' && !has('texture-compression-bc-sliced-3d')))) {
      // A base level under 4x4 is never created compressed (PlayCanvas 2.17: black screen / crash on iOS Safari): exact size, decoded.
      if (img.w < 4 || img.h < 4) note('bcsmall', 'BC texture under 4x4: decoded to rgba8unorm on CPU');
      else note(img.dim === '3d' && has('texture-compression-bc') ? 'bcsw3d' : 'bcsw', `${img.dim === '3d' ? 'texture-compression-bc-sliced-3d' : 'texture-compression-bc'} unavailable: decoding BC1/BC2/BC3 to rgba8unorm on CPU`);
      img.bcSw = o.gf; img.fmt = 'rgba8unorm'; img.bpt = 4; img.bc = false;
      const st = cumStats.bcSw || (cumStats.bcSw = {});
      const sg = st['gf' + o.gf] || (st['gf' + o.gf] = { n: 0, rgba: 0, bc: 0 });
      sg.n++; sg.rgba += estTexBytes(img.w, img.h, img.d, img.layers, img.levels, 4, false);
      sg.bc += estTexBytes(img.w, img.h, img.d, img.layers, img.levels, o.gf === 1 ? 8 : 16, true);
    }
    const depth = o.gf === GF_DEPTH;
    let usage = GPUTextureUsage.TEXTURE_BINDING;
    if (!depth) usage |= GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST;
    if (img.bc && (img.w % 4 || img.h % 4)) { note('bcsize', 'BC texture size not a multiple of 4: rounded up'); img.w = img.w + 3 & ~3; img.h = img.h + 3 & ~3; }
    // Safari 26/WebKit rejects compressed textures with mip levels smaller than 4x4 (2x2, 1x1) or non-block-aligned mips.
    if (IS_WEBKIT && img.bc && img.levels > 1) {
      let maxL = 1;
      while (maxL < img.levels && (img.w >> maxL) >= 4 && (img.h >> maxL) >= 4 &&
             ((img.w >> maxL) & 3) === 0 && ((img.h >> maxL) & 3) === 0) maxL++;
      img.levels = maxL;
    }
    if (img.astc) {
      img.astcInit = new Uint8Array(img.levels * img.layers); img.astcTodo = img.astcInit.length;
      const sa = cumStats.astc || (cumStats.astc = { n: 0, bytes: 0, rgba: 0, uploads: 0, upBytes: 0, ms: 0, fills: 0 });
      sa.n++; sa.bytes += estTexBytes(img.w, img.h, 1, img.layers, img.levels, 16, true); sa.rgba += estTexBytes(img.w, img.h, 1, img.layers, img.levels, 4, false);
    }
    if (o.target && img.dim !== '3d') usage |= GPUTextureUsage.RENDER_ATTACHMENT;
    if (depth) usage |= GPUTextureUsage.RENDER_ATTACHMENT;
    const viewFormats = SRGB[img.fmt] ? [SRGB[img.fmt]] : [];
    img.depth = depth; img.usage = usage; img.viewFormats = viewFormats;
    img.vramBytes = estTexBytes(img.w, img.h, img.d, img.layers, img.levels, img.bpt, img.bc);
    // On adapters without BC, keep the smaller source blocks until a consumer exists.
    // Bind definitions precede draws. Once a view can escape, the texture stays resident.
    if (opts.lazyTex !== false && (img.bcSw || img.astc) && !depth && !img.target && img.dim === '2d') {
      img.pending = new Map();
      cumStats.lazyCreated++;
    } else allocateTexture(img);
    res.set(id, img);
    return img;
  }
  function allocateTexture(img) {
    img.tex = device.createTexture({ size: [img.w, img.h, img.dim === '3d' ? img.d : img.layers], mipLevelCount: img.levels,
      dimension: img.dim === '3d' ? '3d' : '2d', format: img.fmt, usage: img.usage, viewFormats: img.viewFormats,
      ...(compat && img.layers === 6 ? { textureBindingViewDimension: 'cube' } : {}) });
    createdTextures++;
    vramAccountAdd(img.vramBytes);
  }
  function finishPending(img, upload) {
    if (upload) { allocateTexture(img); cumStats.lazyMaterialized++; }
    const pending = img.pending;
    img.pending = null;
    for (const u of pending.values()) {
      cumStats.lazyStagedBytes -= u.bytes.length;
      if (upload) uploadTexBytes(img, u.level, u.layer, 0, 0, u.w, u.th, 1, u.bpr, u.bytes, 0, u.bytes.length);
    }
  }
  // Virtual depth ring for Shadow-Cascade Pass Coalescing: slot K-1 always uses img's own original texture so S holds final cascade.
  function getDepthRingSlot(img, slotIdx) {
    if (!img.ring) img.ring = [];
    img.ringLastFrame = frameNo;
    let s = img.ring[slotIdx];
    if (!s) {
      const tex = device.createTexture({ size: [img.w, img.h, 1], mipLevelCount: img.levels, dimension: '2d',
        format: img.fmt, usage: img.usage, viewFormats: img.viewFormats || [] });
      createdTextures++;
      vramAccountAdd(img.vramBytes);
      s = { tex, tv0: tex.createView({ dimension: '2d', baseMipLevel: 0, mipLevelCount: 1, baseArrayLayer: 0, arrayLayerCount: 1, format: img.fmt }),
        sv0: tex.createView({ dimension: '2d', aspect: 'depth-only' }) };
      img.ring[slotIdx] = s;
    }
    return s;
  }
  // Build a Group-1 GPUBindGroup projecting a D3D9 stage-binding set (stageMask, stageWords) onto any pipeline's
  // canonical layoutK = [mask, cube, vol, cmp, unf]. Because the pipeline's own layoutK/bgl drives every binding entry,
  // a bind-group layout mismatch with the drawing pipeline cannot be expressed.
  function buildBindGroupForLayout(stageMask, stageWords, layoutK, subTid, subView) {
    const k = canonTexKey(layoutK);
    const [mask, cube, vol, cmp, unf] = k;
    const entries = [];
    let sOff = 0;
    for (let s = 0; s < GPU_STAGES; s++) {
      const hasSt = (stageMask >> s) & 1;
      const stBase = sOff;
      if (hasSt) sOff += D_TEXN;
      if (!(mask >> s & 1)) continue;
      const c = cmp >> s & 1, u = unf >> s & 1, isCube = cube >> s & 1, isVol = vol >> s & 1;
      if (hasSt) {
        const tid = stageWords[stBase + T_ID], img = resA[tid];
        let view;
        if (subTid && tid === subTid && subView) view = subView;
        else if (c) view = img && img.depth ? sampleView(img, 0, 0) : dummy.depth;
        else if (img && img.tex && !img.depth && (isCube ? img.layers === 6 : isVol ? img.dim === '3d' : img.dim === '2d' && img.layers === 1))
          view = sampleView(img, stageWords[stBase + T_SRGB], isCube);
        else {
          if (img && img.depth) note('depthread', 'a depth texture sampled without a compare (INTZ-style) is bound as black');
          view = u ? (isCube ? dummy.ucube : isVol ? dummy.u3d : dummy.u2d) : (isCube ? dummy.cube : isVol ? dummy['3d'] : dummy['2d']);
        }
        entries.push({ binding: 2 * s, resource: sampler(stageWords, stBase, c, u, s) });
        entries.push({ binding: 2 * s + 1, resource: view });
      } else {
        entries.push({ binding: 2 * s, resource: c ? dummyCmpSampler : dummySampler });
        entries.push({ binding: 2 * s + 1, resource: c ? dummy.depth : u ? (isCube ? dummy.ucube : isVol ? dummy.u3d : dummy.u2d) : (isCube ? dummy.cube : isVol ? dummy['3d'] : dummy['2d']) });
      }
    }
    return device.createBindGroup({ layout: texBgl(k), entries });
  }
  function rebuildBind(be) {
    if (!be || !be.evicted) return;
    be.bg = buildBindGroupForLayout(be.stageMask, be.stageWords, be.layoutK, be.subTid || 0, be.subView || null);
    if (be.byBgl) {
      for (const av of be.byBgl.values()) evictBundlesFor(av.uid);
      be.byBgl.clear();
    }
    be.evicted = false;
    be.uid = nextUid++;
    be.mark = -1;
    if (ps_.curBind === be) ps_.curBind = null;
    cumStats.vramBindRebuilds++;
  }
  function getBindRingVariant(be, sId, slotObj) {
    if (!be || !be.stageWords) return be;
    if (be.evicted) rebuildBind(be);
    if (!be.ringVariants) be.ringVariants = new Map();
    let v = be.ringVariants.get(slotObj.tex);
    if (!v) {
      v = { bg: buildBindGroupForLayout(be.stageMask, be.stageWords, be.layoutK, sId, slotObj.sv0), bgl: be.bgl, layoutK: be.layoutK,
        imgs: be.imgs, tids: be.tids, rtTids: be.rtTids, mark: -1, uid: nextUid++, evicted: false,
        stageMask: be.stageMask, stageWords: be.stageWords, subTid: sId, subView: slotObj.sv0, byBgl: null, ringVariants: null };
      be.ringVariants.set(slotObj.tex, v);
    }
    return v;
  }
  // Project a D3D9 bind set onto the drawing pipeline's own Group-1 layout.
  // Common case (be.bgl === pe.bgl): single pointer compare, zero allocations.
  function bindForPipe(be, pe) {
    if (!pe.bgl || be.bgl === pe.bgl) return be;
    let v = be.byBgl?.get(pe.bgl);
    if (!v) {
      v = { bg: buildBindGroupForLayout(be.stageMask, be.stageWords, pe.layoutK, be.subTid || 0, be.subView || null),
        bgl: pe.bgl, layoutK: pe.layoutK, imgs: be.imgs, tids: be.tids, rtTids: be.rtTids,
        mark: -1, uid: nextUid++, evicted: false, stageMask: be.stageMask, stageWords: be.stageWords,
        subTid: be.subTid || 0, subView: be.subView || null, byBgl: null, ringVariants: null };
      (be.byBgl ||= new Map()).set(pe.bgl, v);
      cumStats.bindAdapted = (cumStats.bindAdapted || 0) + 1;
    }
    return v;
  }
  // WebGPU clears a texture to zero bytes: opaque black in BC1, but a reserved block (magenta) in ASTC. So a level that is sampled,
  // or written in part, before its first whole upload gets BC1's zero block first.
  function astcBlack(img, level, layer) {
    const i = level * img.layers + layer; if (img.astcInit[i]) return;
    img.astcInit[i] = 1; img.astcTodo--; cumStats.astc.fills++;
    const w = lvlW(img, level), h = lvlH(img, level);
    device.queue.writeTexture({ texture: img.tex, mipLevel: level, origin: [0, 0, layer] }, ASTC.fromBc1(new Uint8Array(w * h / 2), 0, w * 2, w, h),
      { bytesPerRow: w * 4, rowsPerImage: h / 4 }, [w, h, 1]);
  }
  function astcReady(img) { for (let l = 0; l < img.levels; l++) for (let k = 0; k < img.layers; k++) astcBlack(img, l, k); }
  // Sampled view (all levels): srgb variant on request; depth-only aspect for depth textures.
  function sampleView(img, srgb, cube) {
    if (img.astcTodo) astcReady(img);
    if (cube) {
      if (srgb) return img.sv1c || (img.sv1c = img.tex.createView({ dimension: 'cube', aspect: img.depth ? 'depth-only' : 'all',
        format: img.depth ? undefined : SRGB[img.fmt] || img.fmt }));
      return img.sv0c || (img.sv0c = img.tex.createView({ dimension: 'cube', aspect: img.depth ? 'depth-only' : 'all',
        format: img.depth ? undefined : img.fmt }));
    }
    if (srgb) return img.sv1 || (img.sv1 = img.tex.createView({ dimension: img.dim, aspect: img.depth ? 'depth-only' : 'all',
      format: img.depth ? undefined : SRGB[img.fmt] || img.fmt }));
    return img.sv0 || (img.sv0 = img.tex.createView({ dimension: img.dim, aspect: img.depth ? 'depth-only' : 'all',
      format: img.depth ? undefined : img.fmt }));
  }
  // Attachment view of one level/face: level | face << 8 (host/d3d9.c img_lvl).
  function targetView(img, lvl, srgb) {
    if (img.astcTodo) astcReady(img);
    if (lvl === 0) {
      if (srgb) return img.tv0s || (img.tv0s = img.tex.createView({ dimension: '2d', baseMipLevel: 0, mipLevelCount: 1,
        baseArrayLayer: 0, arrayLayerCount: 1, format: SRGB[img.fmt] || img.fmt }));
      return img.tv0 || (img.tv0 = img.tex.createView({ dimension: '2d', baseMipLevel: 0, mipLevelCount: 1,
        baseArrayLayer: 0, arrayLayerCount: 1, format: img.fmt }));
    }
    const key = (lvl << 1) | (srgb ? 1 : 0);
    let v = img.views.get(key);
    if (!v) img.views.set(key, v = img.tex.createView({ dimension: '2d', baseMipLevel: lvl & 255, mipLevelCount: 1,
      baseArrayLayer: lvl >>> 8, arrayLayerCount: 1, format: srgb && SRGB[img.fmt] ? SRGB[img.fmt] : img.fmt }));
    return v;
  }
  const lvlW = (img, lvl) => Math.max(1, img.w >> (lvl & 255)), lvlH = (img, lvl) => Math.max(1, img.h >> (lvl & 255));

  // ---- bind groups: uniforms in group 0 (Storage Draw-Table or dynamic-offset UBO), textures + samplers in group 1 --
  let nextUid = 1;
  const ubuf_ = (binding, minBindingSize) => ({ binding, visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT,
    buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize } });
  const drawEntries = [ubuf_(0, GPU_VC_BYTES), ubuf_(1, GPU_PC_BYTES), ubuf_(2, GPU_UM_BYTES)];
  const drawBgl = device.createBindGroupLayout({ entries: drawEntries });
  const dtBgl = useBundle ? device.createBindGroupLayout({ entries: [
    { binding: 0, visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT, buffer: { type: 'read-only-storage' } },
    { binding: 1, visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT, buffer: { type: 'read-only-storage' } },
  ] }) : null;
  const texBgls = new Map(), layouts = new Map(), dtLayouts = new Map();
  // Collapse sparse stage masks into canonical full-16-stage layouts keyed only by [cube, vol, cmp, unf]:
  // cuts GPUPipelineLayout / D3D12 RootSignature count ~4.8x (164 -> 34 on pipe_seed.json) with zero shader changes.
  const canonicalTexBgl = (device.limits?.maxSamplersPerShaderStage ?? 16) >= GPU_STAGES &&
    (device.limits?.maxSampledTexturesPerShaderStage ?? 16) >= GPU_STAGES;
  // One key per distinct set of entries, so one GPUBindGroupLayout object per set: a draw compares its pipeline's with its bind
  // group's by identity (see draw()).
  const NOTEX = [0, 0, 0, 0, 0];
  const canonTexKey = k => {
    const m = k[0];
    if (!m) return NOTEX;
    const cmp = k[3] & m;
    return [canonicalTexBgl ? 0xffff : m, k[1] & m & ~cmp, k[2] & m & ~cmp, cmp, k[4] & m & ~cmp];
  };
  // Stage kinds: mask (sampled), cube, vol, cmp (depth compare), unf (unfilterable float).
  function texBgl(k) {
    k = canonTexKey(k);
    const key = k.join(',');
    let l = texBgls.get(key);
    if (!l) {
      const [mask, cube, vol, cmp, unf] = k, entries = [];
      for (let s = 0; s < GPU_STAGES; s++) if (mask >> s & 1) {
        const c = cmp >> s & 1, u = unf >> s & 1;
        entries.push({ binding: 2 * s, visibility: GPUShaderStage.FRAGMENT, sampler: { type: c ? 'comparison' : u ? 'non-filtering' : 'filtering' } });
        entries.push({ binding: 2 * s + 1, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: c ? 'depth' : u ? 'unfilterable-float' : 'float',
          viewDimension: c ? '2d' : (cube >> s & 1 ? 'cube' : vol >> s & 1 ? '3d' : '2d') } });
      }
      texBgls.set(key, l = device.createBindGroupLayout({ entries }));
      if (IS_WEBKIT) pipeText.set(l, entries);
    }
    return l;
  }
  function drawLayout(k) {
    k = canonTexKey(k);
    const key = k.join(',');
    let l = layouts.get(key);
    if (!l) {
      layouts.set(key, l = device.createPipelineLayout({ bindGroupLayouts: [drawBgl, texBgl(k)] }));
      if (IS_WEBKIT) pipeText.set(l, [drawEntries, pipeText.get(texBgl(k))]);
    }
    return l;
  }
  function drawLayoutDt(k) {
    k = canonTexKey(k);
    const key = k.join(',');
    let l = dtLayouts.get(key);
    if (!l) dtLayouts.set(key, l = device.createPipelineLayout({ bindGroupLayouts: [dtBgl, texBgl(k)] }));
    return l;
  }
  // Unbound stage: opaque black (Wine's choice); depth: 1.0 (lit).
  const dummySampler = device.createSampler({ magFilter: 'nearest', minFilter: 'nearest', mipmapFilter: 'nearest' });
  const dummyCmpSampler = device.createSampler({ compare: 'less-equal', magFilter: 'linear', minFilter: 'linear', mipmapFilter: 'nearest' });
  const mkDummy = (dim, layers, fmt, data) => {
    const t = device.createTexture({ size: [1, 1, layers], dimension: dim === '3d' ? '3d' : '2d', format: fmt,
      ...(compat && layers === 6 ? { textureBindingViewDimension: 'cube' } : {}),
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | (fmt.startsWith('depth') ? GPUTextureUsage.RENDER_ATTACHMENT : 0) });
    if (data) for (let l = 0; l < layers; l++) device.queue.writeTexture({ texture: t, origin: [0, 0, l] }, data, { bytesPerRow: data.byteLength, rowsPerImage: 1 }, [1, 1, 1]);
    return t;
  };
  const black = new Uint8Array([0, 0, 0, 255]);
  const fzero = new Float32Array([0]);
  const dummy = {
    '2d': mkDummy('2d', 1, 'rgba8unorm', black).createView(),
    cube: mkDummy('2d', 6, 'rgba8unorm', black).createView({ dimension: 'cube' }),
    '3d': mkDummy('3d', 1, 'rgba8unorm', black).createView({ dimension: '3d' }),
    u2d: mkDummy('2d', 1, 'r32float', fzero).createView(),
    ucube: mkDummy('2d', 6, 'r32float', fzero).createView({ dimension: 'cube' }),
    u3d: mkDummy('3d', 1, 'r32float', fzero).createView({ dimension: '3d' }),
  };
  {
    const dt = mkDummy('2d', 1, 'depth24plus-stencil8', null), e = device.createCommandEncoder();
    e.beginRenderPass({ colorAttachments: [], depthStencilAttachment: { view: dt.createView(), depthLoadOp: 'clear', depthClearValue: 1, depthStoreOp: 'store', stencilLoadOp: 'clear', stencilStoreOp: 'store' } }).end();
    device.queue.submit([e.finish()]);
    dummy.depth = dt.createView({ aspect: 'depth-only' });
  }
  const samplers = new Map();
  function sampler(w, t, cmp, unf, st) {
    const linAO = rnGfxSsaoSamplerLin(w, t, cmp, unf, st);
    const key = (linAO ? 'L:' : '') + [w[t + T_AU], w[t + T_AV], w[t + T_AW], w[t + T_MAG], w[t + T_MIN], w[t + T_MIP], w[t + T_ANISO], w[t + T_MAXLEVEL], cmp, unf].join(',');
    let s = samplers.get(key);
    if (s) return s;
    const filt = f => (f >= 2 && !unf) ? 'linear' : 'nearest', mip = w[t + T_MIP], min = w[t + T_MIN], mag = w[t + T_MAG];
    const d = { addressModeU: ADDRESS[w[t + T_AU]] || 'repeat', addressModeV: ADDRESS[w[t + T_AV]] || 'repeat', addressModeW: ADDRESS[w[t + T_AW]] || 'repeat',
      magFilter: filt(mag), minFilter: filt(min), mipmapFilter: mip >= 2 && !unf ? 'linear' : 'nearest', lodMinClamp: w[t + T_MAXLEVEL] };
    if (!mip) d.lodMaxClamp = w[t + T_MAXLEVEL];        // D3DTEXF_NONE: the top level only
    if (d.lodMaxClamp !== undefined && d.lodMaxClamp < d.lodMinClamp) d.lodMaxClamp = d.lodMinClamp;
    if (cmp) { d.compare = 'less-equal'; d.magFilter = d.minFilter = 'linear'; d.mipmapFilter = 'nearest'; }   // NVIDIA PCF: bilinear
    else if ((min === 3 || mag === 3) && w[t + T_ANISO] > 1 && !unf && mip !== 1) {
      // D3DTEXF_ANISOTROPIC at the game's D3DSAMP_MAXANISOTROPY. WebGPU needs all three filters linear for it; without
      // mips (MIPFILTER NONE) lodMaxClamp holds the top level, so a linear mip filter changes nothing there.
      d.magFilter = d.minFilter = d.mipmapFilter = 'linear'; d.maxAnisotropy = Math.min(16, Math.max(w[t + T_ANISO], afForce));
    } else if (afForce > 1 && !unf && mag >= 2 && min >= 2 && mip >= 2) {
      d.maxAnisotropy = afForce;     // trilinear mipmapped stage: anisotropic footprint at the same filters (?af=0: off)
    }
    if (w[t + T_LODBIAS]) note('lodbias', 'D3DSAMP_MIPMAPLODBIAS ignored (WebGPU samplers have no LOD bias)');
    if (linAO) { d.magFilter = 'linear'; d.minFilter = 'linear'; d.maxAnisotropy = undefined; }
    samplers.set(key, s = device.createSampler(d));
    return s;
  }
  // GPU_BINDS: the bind group of a stage set; images it samples are listed for settle/used and for GPU_FREE.
  const texBinds = new Map();            // image id -> bind ids naming it
  let clearEpoch = 0;                    // bumped by every pending load-op clear: binds re-check their images
  function unbind(id) {
    const old = bindArr[id];
    if (!old) return;
    evictBundlesFor(old.uid);
    if (old.byBgl) {
      for (const av of old.byBgl.values()) evictBundlesFor(av.uid);
      old.byBgl.clear();
    }
    if (old.ringVariants) {
      for (const rv of old.ringVariants.values()) {
        evictBundlesFor(rv.uid);
        if (rv.byBgl) { for (const av of rv.byBgl.values()) evictBundlesFor(av.uid); rv.byBgl.clear(); }
      }
      old.ringVariants.clear();
    }
    bindArr[id] = undefined;
    liveBinds--;
    if (old.tids) {
      for (let i = 0; i < old.tids.length; i++) {
        const tid = old.tids[i], ks = texBinds.get(tid);
        if (ks) {
          ks.delete(id);
          if (!ks.size) texBinds.delete(tid);
        }
      }
    }
  }
  function makeBinds(id, h, a) {
    unbind(id);
    const mask = h[a + 1];
    const layoutK = canonTexKey([mask, h[a + 2], h[a + 3], h[a + 4], has('float32-filterable') ? 0 : h[a + 5]]);
    const base = a + 6;
    const imgs = [], tids = [], rtTids = [];
    let nSt = 0;
    for (let m = mask; m; m &= m - 1) nSt++;
    const stageWords = nSt ? new Uint32Array(nSt * D_TEXN) : null;
    let sOff = 0;
    for (let s = 0; s < GPU_STAGES; s++) if (mask >> s & 1) {
      const t = base + D_TEXN * s;
      for (let j = 0; j < D_TEXN; j++) stageWords[sOff + j] = h[t + j];
      sOff += D_TEXN;
      const tid = h[t + T_ID], img = resA[tid];
      if (tid) {
        if (img) {
          if (img.pending) finishPending(img, true);
          imgs.push(img);
          if (img.target || img.depth) rtTids.push(tid);
        }
        tids.push(tid);
        let ks = texBinds.get(tid);
        if (!ks) texBinds.set(tid, ks = new Set());
        ks.add(id);
      }
    }
    const bgl = texBgl(layoutK);
    bindArr[id] = { bg: buildBindGroupForLayout(mask, stageWords, layoutK, 0, null), bgl, layoutK, imgs, tids,
      rtTids: rtTids.length ? rtTids : null, mark: -1, uid: nextUid++, evicted: false,
      stageMask: mask, stageWords, subTid: 0, subView: null, byBgl: null, ringVariants: null };
    liveBinds++;
  }
  function dropBinds(id) {             // an image went away: bind groups that sample it are gone too
    const ks = texBinds.get(id);
    if (!ks) return;
    const ids = [...ks];
    texBinds.delete(id);
    for (let i = 0; i < ids.length; i++) unbind(ids[i]);
  }

  // ---- pipelines ---------------------------------------------------------------------------------------------
  function blendState(w, a) {
    if (!w[a + D_BLEND]) return undefined;
    const one = (src, dst, op) => {
      let s = BLEND[src], d = BLEND[dst];
      if (src === 12) { s = 'src-alpha'; d = 'one-minus-src-alpha'; }       // BOTHSRCALPHA
      if (src === 13) { s = 'one-minus-src-alpha'; d = 'src-alpha'; }       // BOTHINVSRCALPHA
      if (op >= 4) { s = 'one'; d = 'one'; }                                // MIN/MAX ignore the factors
      if (!s || !d || !BLENDOP[op]) fail(`blend ${src}/${dst}/${op}`);
      return { srcFactor: s, dstFactor: d, operation: BLENDOP[op] };
    };
    const color = one(w[a + D_SRCB], w[a + D_DSTB], w[a + D_BOP]);
    const alpha = w[a + D_SEPA] ? one(w[a + D_SRCBA], w[a + D_DSTBA], w[a + D_BOPA]) : { ...color };
    // An alpha factor may not be a color one (WebGPU: src/dst in the alpha slot read alpha anyway)
    for (const k of ['srcFactor', 'dstFactor']) alpha[k] = alpha[k].replace(/^(one-minus-)?(src|dst)$/, '$1$2-alpha');
    return { color, alpha };
  }
  function stencilFace(w, a, ccw) {
    const two = w[a + D_TWOSIDED] && ccw;
    return { compare: CMP[w[a + (two ? D_CSFUNC : D_SFUNC)]] || 'always', failOp: STENCILOP[w[a + (two ? D_CSFAIL : D_SFAIL)]] || 'keep',
      depthFailOp: STENCILOP[w[a + (two ? D_CSZFAIL : D_SZFAIL)]] || 'keep', passOp: STENCILOP[w[a + (two ? D_CSPASS : D_SPASS)]] || 'keep' };
  }
  // Device-wide WGSL module cache keyed by content hash: avoids redundant Tint/Metal compiles across duplicate shaders
  // (~10.4% of Mafia II's 11,138-shader corpus are byte-identical WGSL), shared VS retype variants, and boot pre-warming.
  const fnv = (str, h = 0x811c9dc5) => { for (let i = 0; i < str.length; i++) h = Math.imul(h ^ str.charCodeAt(i), 0x01000193); return h >>> 0; };
  const objHash = str => fnv(str).toString(36) + '.' + fnv(str, 0x9e3779b9).toString(36) + '.' + str.length.toString(36);
  const shaderHash = (isPs, inputs, code) => objHash((isPs ? 'p' : 'v') + inputs.join(',') + '|' + code);   // after shaderText
  // The WGSL this device runs. The seed and the game's shaders both go through it, so their hashes match.
  const shaderText = (code, isPs) => {
    if (!useBundle) code = compactUniforms(code, isPs);
    if (compat) code = compatSrgb(code, isPs);
    if (isPs) { code = rnGfxAaBranch(code); code = rnGfxFoldRsqRcp(code); }
    return isPs && opts.toyotaShadows ? collapseShadowPcf4(code) : code;
  };
  const pk = { present: 0, draws: 0, passes: 0, clears: 0, pipes: 0, shaders: 0, modHits: 0, modMisses: 0, reads: 0, skipped: 0, ms: 0, upms: 0, prehits: 0, inFlightHits: 0, packetAsync: 0, syncFallbacks: 0, prewarm: 0, pipewait: 0, parked: 0, lateSkip: 0, gate: 0,
    bundleHits: 0, bundleMisses: 0, bundleBuilds: 0, bundleFirstSeen: 0, bundleDraws: 0, directDraws: 0, execBundles: 0 };
  // A live GPUShaderModule costs ~100x its WGSL length in V8 external memory in Chrome (Air M5, Chrome 158: 100 modules of
  // 100 KB WGSL -> +978 MB "External memory reported"; textures, buffers, bundles and SAB uploads -> +0). Keeping all of
  // Mafia II's ~6,500 modules (42 MB WGSL, ~4.2 GB) pinned the GPU worker's V8 global heap at its ~8.4 GB cap (the 4 GB wasm
  // SAB is the rest), so V8 ran a full Mark-Compact after every frame (census/V10_CLAUDE_B_GPU.md). Pipelines do not need
  // their modules once created: modules are kept in an LRU bounded by WGSL bytes, and rebuilt if a new pipeline needs one.
  // The GPU process pays far more than that: each live module holds its compiler IR there, ~960 KB per 5.6 KB of WGSL
  // (Air, Chrome 158: 468 fragment shaders = +450 MB in 64 KB arena blocks, +25 MB for their 468 pipelines; dropping the
  // modules frees it all, pipelines keep none). Recreating one costs ~0.6 ms, so the LRU only covers bursts.
  const modCache = new Map();                       // hash -> {m, n}, least recently used first
  const MOD_BUDGET = (opts.modBudget || (IS_WEBKIT ? 16384 : 2048)) << 10;   // WebKit: 16 MB (see IS_WEBKIT)                       // 256 KB (4ad7580) was the only change from gen5 to gen5m, the build the maintainer
  // found atrocious in the first seconds of a chapter (2026-12-17 diag); every evicted module is recompiled in the GPU process.
  let modBytes = 0, modSweepAt = 0;
  // Per-module idle expiry: keeps the full 2 MB burst cache during chapter-entry storms while freeing Tint IR
  // (~1 MB/module in Chrome's GPU process) for modules untouched for 4 s, even while driving (-375 MB GPU RAM).
  // Skip on WebKit: it kept each module's WGSL AST (~150-215 KB) after wrapper GC, so evict + rebuild can grow memory.
  // Dropping the reference is not enough: the module lives in the GPU process until this worker's garbage collector frees its small
  // wrapper, which it may not do for minutes. Short-lived ImageData counts as memory outside the heap and makes it collect now.
  let oilpanDirty = 0;
  function oilpanSweep(force = false) {
    if (IS_WEBKIT || typeof ImageData !== 'function') return;
    if (!force && oilpanDirty < 40) return;
    oilpanDirty = 0;
    const t0 = performance.now();
    try { for (let k = 0; k < 14; k++) { let d = new ImageData(2048, 2048); d = null; } } catch {}
    const ms = performance.now() - t0;
    cumStats.gcSweeps = (cumStats.gcSweeps || 0) + 1; cumStats.gcSweepMaxMs = Math.max(cumStats.gcSweepMaxMs || 0, ms);
  }
  function sweepModCache(now) {
    if (IS_WEBKIT || now - modSweepAt < 2000) return;
    modSweepAt = now;
    const cut = now - 4000;
    let dropped = 0;
    for (const [k, v] of modCache) {
      if (v.t > cut) break;
      modCache.delete(k); modBytes -= v.n; dropped++;
    }
    if (dropped > 0) { oilpanDirty += dropped; if (dropped >= 10 || oilpanDirty >= 24) oilpanSweep(true); }
  }
  const cumStats = { modHits: 0, modMisses: 0, bootPrewarm: 0, stagePrewarm: 0, prehits: 0, inFlightHits: 0, packetAsync: 0, syncFallbacks: 0, skipped: 0,
    bundleHits: 0, bundleMisses: 0, bundleBuilds: 0, bundleFirstSeen: 0, bundleDraws: 0, directDraws: 0, execBundles: 0,
    discardColor: 0, discardDepth: 0, discardStencil: 0, preStageCopies: 0, discardRenames: 0,
    // writeBuffer anatomy (bytes and calls by source) and bufData path/flag census: what the 1080p CDP profile's 42% writeBuffer is made of
    wbCalls: 0, wbBytes: 0, wbBlob: 0, wbBlobFlushes: 0, wbVtx: 0, wbIdx: 0, wbUni: 0, wbDt: 0, wbDtCalls: 0, wbBufDirect: 0,
    bdCalls: 0, bdBytes: 0, bdPre: 0, bdRename: 0, bdInPass: 0, bdFallback: 0, bdFlagDiscard: 0, bdFlagNoOverwrite: 0, bdUsedThisEnc: 0,
    qResolves: 0, qResolvedSlots: 0, qSplits: 0,
    // why a draw ran direct (sum = directDraws): draw() path (not Draw-Table / instanced / occlusion), run < 6, arena or
    // renamed-dyn buffers, chunk < 6, first/second sighting, same chunk twice in one encoder, no free bundle block;
    // ddFirstHot = first-seen draws reading a buffer a GPU_BUFDATA wrote in this or the previous encoder (relocked rings)
    ddDraw: 0, ddShortRun: 0, ddArena: 0, ddSmallChunk: 0, ddFirstSeen: 0, ddFirstHot: 0, ddDupEnc: 0, ddNoBlock: 0,
    // ddFirstSeen split: ddFsAdmit = sightings that later became a bundle ((needHits-1)*len at build), ddFsEvicted = first-seen
    // draws of a chunk whose bundle was evicted before (re-admission), bundleEvictLru = capacity evictions; rest = transient
    ddFsAdmit: 0, ddFsEvicted: 0, bundleEvictLru: 0,
    // Native 1080p optimization telemetry:
    voFieldsOrig: 0, voFieldsKept: 0, voClipStripped: 0, voCompactMods: 0,
    lazyCreated: 0, lazyMaterialized: 0, lazyStagedBytes: 0,
    vramLiveBytes: 0, vramPeakBytes: 0, vramTexLive: 0, vramTexPeak: 0,
    blitsElided: 0, shadowCoalesceGroups: 0, shadowPassesSaved: 0 };
  const scopeLost = () => {};          // popErrorScope rejects only when the device is gone; device.lost reports that once
  function shaderMod(code, h = objHash(code)) {
    let e = modCache.get(h);
    if (e) { pk.modHits++; cumStats.modHits++; e.t = performance.now(); modCache.delete(h); modCache.set(h, e); return e.m; }
    pk.modMisses++; cumStats.modMisses++;
    device.pushErrorScope('validation');
    const m = device.createShaderModule({ code });
    if (IS_WEBKIT) pipeText.set(m, code);
    device.popErrorScope().then(e => { if (e && !lost) report(`gpu.js: shader module ${h}: ${e.message}`); }, scopeLost);
    modCache.set(h, { m, n: code.length, t: performance.now() });
    if (!IS_WEBKIT && cumStats.modMisses % 80 === 0) { oilpanDirty += 24; }
    modBytes += code.length;
    for (const [k, v] of modCache) {
      if (modBytes <= MOD_BUDGET || v.m === m) break;
      modCache.delete(k); modBytes -= v.n;
    }
    return m;
  }
  function psVoMask(ps, useDt) {
    const k = useDt ? 'dtVoMask' : 'voMask';
    if (ps[k] !== undefined) return ps[k];
    const code = useDt ? (ps.dtCode || (ps.dtCode = dtWgsl(ps.code, true))) : ps.code;
    return (ps[k] = computePsVoMask(code));
  }
  function psModule(ps, useDt) {
    if (useDt) return shaderMod(ps.dtCode || (ps.dtCode = dtWgsl(ps.code, true)), ps.dtMh || (ps.dtMh = objHash(ps.dtCode)));
    const c = ps.compCode || (ps.compCode = compactPsVoWgsl(ps.code, psVoMask(ps, false)));
    return shaderMod(c, ps.compMh || (ps.compMh = objHash(c)));
  }
  // The vertex module of a VS for one declaration: inputs retyped to the elements, missing ones constant (0, 0, 0, 1).
  function vsModule(vs, retype, useDt, posOnly = false, voMask = -1) {
    const map = useDt ? (vs.dtMods || (vs.dtMods = new Map())) : vs.mods;
    const key = retype.join(',') + (posOnly ? '|P' : (voMask >= 0 ? '|V' + voMask : ''));
    const got = map.get(key);                       // the module's hash: its WGSL is rebuilt only if the LRU dropped it
    if (got !== undefined && modCache.has(got)) return shaderMod(null, got);
    let code = useDt ? (vs.dtCode || (vs.dtCode = dtWgsl(vs.code, false))) : vs.code;
    for (let k = 0; k < 16; k++) {
      const r = retype[k];
      if (!r) continue;
      if (r === 'missing') {
        code = code.replace(new RegExp(`,? *@location\\(${k}\\) v${k}: vec4f`), '');
        code = code.replace(new RegExp(`\\bi\\.v${k}\\b`, 'g'), 'vec4f(0.0, 0.0, 0.0, 1.0)');
      } else if (r === 'bgra') {
        code = code.replace(new RegExp(`\\bi\\.v${k}\\b`, 'g'), `(i.v${k}.bgra)`);
      } else {
        const [, ty, conv] = VTYPE[r];
        code = code.replace(`@location(${k}) v${k}: vec4f`, `@location(${k}) v${k}_r: ${ty}`);
        code = code.replace(new RegExp(`\\bi\\.v${k}\\b`, 'g'), conv(`i.v${k}_r`));
      }
    }
    if (posOnly) code = semStripVsPosOnly(code);
    else if (voMask >= 0) code = compactVsVoWgsl(code, voMask, got === undefined ? cumStats : null);
    const h = got !== undefined ? got : objHash(code);
    map.set(key, h);
    return shaderMod(code, h);
  }
  // Vertex buffer layout of a draw: the streams the VS inputs read, in stream order (WebGPU has 8 slots).
  function vertexState(w, a, vs, decl) {
    const streams = new Map(), retype = new Array(16).fill(0);
    for (let k = 0; k < 16; k++) {
      const inp = vs.inputs[k];
      if (!inp) continue;
      const usage = (inp >>> 8) & 255, index = inp & 255;
      const e = decl.find(e => e.stream < 16 && e.usage === usage && e.index === index);
      if (!e) { retype[k] = 'missing'; continue; }
      const vt = VTYPE[e.type] || fail(`vertex element type ${e.type}`);
      let format = vt[0];
      if (vt[1]) retype[k] = e.type;
      if (e.type === 4 && !bgraOk) { format = 'unorm8x4'; retype[k] = 'bgra'; }
      let st = streams.get(e.stream);
      if (!st) streams.set(e.stream, st = []);
      st.push({ shaderLocation: k, offset: e.offset, format, size: VSIZE[e.type] });
    }
    const order = [...streams.keys()].sort((x, y) => x - y);
    if (order.length > 8) fail(`${order.length} vertex streams (WebGPU: 8)`);
    const buffers = order.map(s => {
      const sw = a + D_STREAM + 4 * s, stride = w[sw + S_STRIDE];
      return { arrayStride: stride, stepMode: w[sw + S_STEP] ? 'instance' : 'vertex',
        attributes: streams.get(s).map(({ shaderLocation, offset, format }) => ({ shaderLocation, offset, format })) };
    });
    return { order, buffers, retype };
  }
  // GPU_PIPE: id, color GF, depth GF (GPU_NODS none), f32 mask, D_N words at a + 4. opts.pipelines: 'sync' (default:
  // never a missing draw; a new pipeline costs the GPU process its compile before the frame goes on) or 'async' (draws
  // are skipped until their pipeline compiled: the Dolphin "skip" trade, frames missing objects).
  let pending = 0;
  const pipeMode = opts.pipelines || 'sync';
  // A packet waits at most PIPE_BUDGET ms for the new pipelines it needs. A pipeline still compiling then is parked:
  // its draws are skipped (counted as lateSkip). The renderer holds the previous clean frame while lateSkip > 0 and tells
  // the page it is compiling shaders, so a half-drawn "layered" world frame is never presented. Keeping the wait short
  // (4 ms) bounds packet waste: an incomplete frame is gated anyway, and the deferred compile queue feeds the driver
  // at its own 2-at-a-time pace instead of flooding it with every new pipeline of a chapter load at once.
  const PIPE_BUDGET = opts.pipeBudget ?? 6;   // the 6 ms of the fluid 2026-12-16 sessions
  const SPEC_LIVE = 1;                              // speculative (prewarm/stage) compiles in flight once live,
  const SPEC_IDLE = 2;                              // ... while a frame-critical compile is pending / while none is
  let critPending = 0, frameNo = 0;                      // parked pipelines still compiling; presents so far
  const GATE_MS = 1000;                                  // the longest a world entry holds the loading picture
  let gating = false, gateArmed = true, gateStartMs = 0, lastFrameDraws = 0; // current present is held until a clean frame is ready
  const notifySettle = msg => { try { opts.onSettle?.(msg); } catch (e) { report('gpu.js: onSettle: ' + (e?.message || e)); } };
  // The pipeline a GPU_PIPE record describes (h[a] = id, ...): {desc, bgl, layoutK, order, ...}, null if an object is missing.
  const getLiveSh = id => shaders.get(id), getLiveDl = id => decls.get(id);
  function descOfObjs(h, a, vs, ps, decl) {
    if (!vs || !ps || !decl) return null;
    const rtgf = h[a + 1], dsgf = h[a + 2], f32m = h[a + 3], w = h, wa = a + 4;
    const k = [ps.texMask, ps.cubeMask, ps.volMask, ps.cmpMask, has('float32-filterable') ? 0 : f32m];
    const vstate = vertexState(w, wa, vs, decl);
    let instanced = vstate.buffers.some(b => b.stepMode === 'instance');
    if (!instanced) {
      for (let s = 0; s < 16; s++) if (w[wa + D_STREAM + 4 * s + S_STEP]) { instanced = true; break; }
    }
    const useDt = useBundle && !instanced;
    const rt = { fmt: cfmt(GF[rtgf][0]) }, ds = dsgf === GPU_NODS ? null : { fmt: GF[dsgf][0] };
    const topoId = w[wa + D_TOPO], topo = TOPO[topoId] || fail(`topology ${topoId}`);
    const lineish = topoId <= 3;
    const cull = w[wa + D_CULL] === 3 ? 'back' : w[wa + D_CULL] === 2 ? 'front' : 'none';
    const srgb = w[wa + D_SRGBW] && SRGB[rt.fmt];
    const cwrite = w[wa + D_CWRITE] & 15;
    const usesDs = !!(ds && (w[wa + D_ZEN] || w[wa + D_STEN] || (ps.sem || (ps.sem = semAnalyzePs(ps.code))).hasFragDepth));
    const color = rt.fmt ? [{ format: srgb ? SRGB[rt.fmt] : rt.fmt, blend: FLOAT32.has(rt.fmt) && !has('float32-blendable') ? undefined : blendState(w, wa),
      writeMask: cwrite }] : [];
    const slope = new Float32Array(w.buffer, w.byteOffset + (wa + D_SBIAS) * 4, 1)[0];
    let depthStencil;
    if (ds) {
      const sten = !!w[wa + D_STEN];
      depthStencil = { format: ds.fmt, depthWriteEnabled: !!(w[wa + D_ZEN] && w[wa + D_ZWRITE]),
        depthCompare: w[wa + D_ZEN] ? CMP[w[wa + D_ZFUNC]] : 'always',
        stencilFront: sten ? stencilFace(w, wa, false) : undefined, stencilBack: sten ? stencilFace(w, wa, true) : undefined,
        stencilReadMask: sten ? w[wa + D_SMASK] & 255 : 0xff, stencilWriteMask: sten ? w[wa + D_SWMASK] & 255 : 0,
        depthBiasSlopeScale: lineish ? 0 : slope };     // D3DRS_DEPTHBIAS is added by the vertex shader (host/sm3.c)
    }
    // Depth-only / color-write-disabled passes without per-pixel discard or frag_depth drop the PS and strip VS varyings.
    const psem = ps.sem || (ps.sem = semAnalyzePs(ps.code));
    const canDropPs = !psem.hasFragDepth && (!psem.hasDiscard || !!psem.uniformDiscard);
    const isDepthOnly = canDropPs && color.length === 0;
    const isEmptyColor = canDropPs && color.length > 0 && cwrite === 0;
    const posOnly = isDepthOnly || isEmptyColor;
    const uDiscard = posOnly ? psem.uniformDiscard : null;
    const emptyBinds = posOnly;
    const layoutK = canonTexKey(emptyBinds ? NOTEX : k);
    const fragDesc = isDepthOnly ? undefined
      : isEmptyColor ? { module: getEmptyPsMod(), entryPoint: 'main', targets: color }
      : { module: psModule(ps, useDt), entryPoint: 'main', targets: color };
    const voMask = !posOnly ? psVoMask(ps, useDt) : -1;
    const desc = { layout: useDt ? drawLayoutDt(layoutK) : drawLayout(layoutK),
      vertex: { module: vsModule(vs, vstate.retype, useDt, posOnly, voMask), entryPoint: 'main', buffers: vstate.buffers },
      fragment: fragDesc,
      primitive: { topology: topo, frontFace: 'cw', cullMode: lineish ? 'none' : cull,
        stripIndexFormat: topo.endsWith('strip') && w[wa + D_IFMT] ? (w[wa + D_IFMT] === 1 ? 'uint16' : 'uint32') : undefined },
      depthStencil };
    const fullOpaque = !w[wa + D_BLEND] && cwrite === 15 && !psem.hasDiscard && !w[wa + D_ZEN] && !w[wa + D_STEN] && !psem.hasFragDepth && topoId === 4 && !instanced;
    const v0Stride = vstate.buffers.length ? vstate.buffers[0].arrayStride : 0;
    const v0Attr = vstate.buffers.length ? vstate.buffers[0].attributes.find(x => x.shaderLocation === 0) : null;
    return { desc, bgl: texBgl(layoutK), layoutK, order: vstate.order, sten: !!(ds && w[wa + D_STEN]), blend: !!w[wa + D_BLEND], instanced, useDt, uDiscard, emptyBinds, isSnow: !!ps?.isSnow, isGamma: !!ps?.isGamma, isSsaoGen: !!ps?.isSsaoGen, isSsaoHBlur: !!ps?.isSsaoHBlur, isSsaoVBlur: !!ps?.isSsaoVBlur,
      usesDs, hasDs: !!ds, cwrite, fullOpaque, vsNdc: !!vs.ndcQuad, vsQuad2d: !!vs.quad2d, v0Stride, v0Off: v0Attr ? v0Attr.offset : -1, v0Fmt: v0Attr ? v0Attr.format : '' };
  }
  const descOfWith = (h, a, getSh, getDl) => descOfObjs(h, a, getSh(h[a + 4 + D_VS]), getSh(h[a + 4 + D_PS]), getDl(h[a + 4 + D_DECL]));
  const pipeMeta = d => ({ bgl: d.bgl, layoutK: d.layoutK, order: d.order, sten: d.sten, blend: d.blend, instanced: d.instanced, useDt: d.useDt, uDiscard: d.uDiscard || null, emptyBinds: !!d.emptyBinds, isSnow: !!d.isSnow, isGamma: !!d.isGamma, isSsaoGen: !!d.isSsaoGen, isSsaoHBlur: !!d.isSsaoHBlur, isSsaoVBlur: !!d.isSsaoVBlur,
    usesDs: !!d.usesDs, hasDs: !!d.hasDs, cwrite: d.cwrite, fullOpaque: !!d.fullOpaque, vsNdc: !!d.vsNdc, vsQuad2d: !!d.vsQuad2d, v0Stride: d.v0Stride || 0, v0Off: d.v0Off ?? -1, v0Fmt: d.v0Fmt || '' });
  const descOf = (h, a) => descOfWith(h, a, getLiveSh, getLiveDl);
  // Per bound slot: arrayStride of instance-stepped streams, minus the stride of per-vertex ones (draw-time range clamps).
  const instStrides = (w, wa, order) => order.map(s => w[wa + D_STREAM + 4 * s + S_STEP] ? w[wa + D_STREAM + 4 * s + S_STRIDE] : -w[wa + D_STREAM + 4 * s + S_STRIDE]);
  function applyPipeMeta(pe, m, h, wa) {
    let s1 = -1;
    if (m.order.length === 1) s1 = m.order[0];
    pe.bgl = m.bgl; pe.layoutK = m.layoutK; pe.order = m.order; pe.s1 = s1; pe.s1mask = s1 >= 0 ? (1 << s1) : 0;
    pe.sten = m.sten; pe.blend = m.blend; pe.instanced = m.instanced; pe.useDt = m.useDt;
    pe.uDiscard = m.uDiscard || null; pe.emptyBinds = !!m.emptyBinds; pe.usesDs = !!m.usesDs; pe.hasDs = !!m.hasDs; pe.isSnow = !!m.isSnow; pe.isGamma = !!m.isGamma; pe.isSsaoGen = !!m.isSsaoGen; pe.isSsaoHBlur = !!m.isSsaoHBlur; pe.isSsaoVBlur = !!m.isSsaoVBlur;
    pe.cwrite = m.cwrite ?? 15; pe.fullOpaque = !!m.fullOpaque; pe.vsNdc = !!m.vsNdc; pe.vsQuad2d = !!m.vsQuad2d;
    pe.v0Stride = m.v0Stride || 0; pe.v0Off = m.v0Off ?? -1; pe.v0Fmt = m.v0Fmt || '';
    pe.istr = instStrides(h, wa, m.order);
  }
  function attachPipeWaiter(e, pe) {
    if (!e.waiters) { e.waiters = []; critPending++; }
    e.waiters.push(pe);
  }
  function settlePipeWaiters(e, p) {
    const ws = e.waiters;
    if (!ws) return;
    e.waiters = null;
    critPending--;
    for (let i = 0; i < ws.length; i++) {
      const w = ws[i];
      if (p) w.p = p;
      w.late = false;
    }
    if (!lost && !stopped) pcPump();
  }
  const pktFreshKeys = new Set();
  const deferQ = [];                          // new pipelines waiting for a compile slot (bounded work per tick)
  let deferActive = 0;                        // new-pipeline createRenderPipelineAsync calls in flight
  const DEFER_MAX = Math.max(1, opts.pipeCompileMax ?? Infinity);   // parked pipelines all compile at once, as gen0 (a4ef6e1) did
  // Every pipeline of the game is made here. On an engine that compiles on the submit queue (pcSerialEngine) web/pipe_helper.js compiles
  // it first on its own queue and the create below finds Metal's code ready. HELPERS of them work side by side, one job each, what a
  // frame waits for first. helper: null not needed yet, false gone for good or not WebKit (then pcPump's pauses are all there is).
  // Once pictures are on screen every WebKit goes that way, seen to be serial or not: on a repeat visit Metal's cache answers the whole
  // pre-warm in 5 s, pcProbe has nothing slow to measure, and the first pipeline that is really new held the picture 797 ms (iPhone 15 Pro).
  let helper = IS_WEBKIT && !useBundle && typeof Worker === 'function' ? null : false, helperN = 0;      // else the list of {w, job}
  const HELPERS = 3, beside = () => helper !== false && (pcSerialEngine || !firstFrame);
  const helperQ = [], pipeLog = [];                                 // pipeLog: [ended at, urgent, ms queued, ms in the helper, ms of the create here]
  async function createPipe(desc, urgent = false) {
    const t0 = performance.now(); let t1 = t0, ms = 0;
    if (beside() && !lost && !stopped) {
      const text = helperDesc(desc);
      if (text) await new Promise(done => { const job = { text, done, id: ++helperN, at: 0, ms: 0 }; job.done = () => { t1 = job.at; ms = job.ms; done(); }; if (urgent) helperQ.unshift(job); else helperQ.push(job); helperNext(); });
    }
    const t2 = performance.now(), p = await device.createRenderPipelineAsync(desc);
    if (pipeLog.length < 3000) pipeLog.push([Math.round(performance.now()), +urgent, Math.round(ms ? t1 - t0 : 0), Math.round(ms), Math.round(performance.now() - t2)]);
    return p;
  }
  function helperDesc(d) {
    const layout = pipeText.get(d.layout), vs = pipeText.get(d.vertex.module), ps = d.fragment && pipeText.get(d.fragment.module);
    if (!layout || !vs || (d.fragment && !ps)) return null;
    return { ...d, layout, vertex: { ...d.vertex, module: vs }, fragment: d.fragment && { ...d.fragment, module: ps } };
  }
  function helperNext() {
    while (helperQ.length && helper !== false) {
      let h = helper?.find(x => !x.job);
      if (!h && helper && helper.length >= HELPERS) return;
      try {
        if (!h) {
          (helper ||= []).push(h = { w: new Worker(new URL('pipe_helper.js', opts.helperBase || globalThis.document?.baseURI || globalThis.location.href)), job: null });
          const me = h;
          me.w.onmessage = ({ data }) => {
            if (!helper || !helper.includes(me)) return;
            if (data.dead !== undefined) return helperEnd(data.dead);
            const job = me.job;
            if (!job || data.id !== job.id) return;
            clearTimeout(job.late); me.job = null; job.ms = data.ms;
            cumStats.helped = (cumStats.helped || 0) + 1; cumStats.helpedMs = Math.round((cumStats.helpedMs || 0) + data.ms);
            globalThis.rnRumHelped?.(data.ms);
            job.done(); helperNext();
          };
          me.w.onerror = e => { e.preventDefault?.(); if (helper && helper.includes(me)) helperEnd(e.message || 'worker error'); };
          me.w.postMessage({ features: requiredFeatures, limits: stageLimits(adapter) });
        }
        const job = h.job = helperQ.shift();
        job.at = performance.now();
        job.late = setTimeout(() => helperEnd('no answer for 20 s'), 20000);
        h.w.postMessage({ id: job.id, desc: job.text });
      } catch (e) { helperEnd(e?.message || e); }
    }
  }
  // why: one failed, and none is tried again on this device. No why: the renderer stops.
  function helperEnd(why) {
    const gone = helper || [], jobs = helperQ.splice(0);
    helper = false;
    for (const h of gone) { try { h.w.terminate(); } catch {} if (h.job) { clearTimeout(h.job.late); jobs.unshift(h.job); h.job = null; } }
    if (why && !lost && !stopped) report(`gpu.js: the compile helper is gone (${why}): pipelines compile between frames again`);
    for (const j of jobs) j.done();
  }
  onLoss.wait(new Promise(() => {})).then(() => helperEnd());
  onAbort.wait(new Promise(() => {})).then(() => helperEnd());
  function pumpDefer(maxJobs = 1) {
    if (lost || stopped) return;
    let n = 0;
    while (deferQ.length && deferActive < DEFER_MAX && n < maxJobs) {
      const job = deferQ.shift();
      if (!job || job.state !== 'queued') continue;
      startDeferJob(job);
      n++;
    }
  }
  function startDeferJob(job) {
    if (lost || stopped || !job || job.state !== 'queued') return;
    const { raw, vsObj, psObj, dlObj, e, key } = job;
    // Build the descriptor from the immutable shader/decl objects captured when the packet arrived, decoupled from
    // numeric pipeline/shader IDs so recycled IDs can never alias a queued compile.
    const d = descOfObjs(raw, 0, vsObj, psObj, dlObj);
    if (!d) {
      job.state = 'failed';
      e.defer = null;
      if (warm.get(key) === e) warm.delete(key);
      settlePipeWaiters(e, null);
      return;
    }
    const meta = pipeMeta(d);
    e.meta = meta; e.defer = null;
    if (e.waiters) {
      for (let i = 0; i < e.waiters.length; i++) applyPipeMeta(e.waiters[i], meta, raw, 4);
    }
    job.state = 'started';
    deferActive++;
    const t0 = performance.now();
    e.promise = createPipe(d.desc, true).then(q => {
      e.p = q; e.promise = null;
      if (!beside()) costSeen(performance.now() - t0);   // there the time includes the helper's queue
      settlePipeWaiters(e, q);
    }, err => {
      e.promise = null;
      if (warm.get(key) === e) warm.delete(key);
      settlePipeWaiters(e, null);
      if (!lost) report(`gpu.js: pipeline refused, its draws are skipped: ${err.message}`);
    }).finally(() => {
      deferActive--;
      if (!lost && !stopped) { pumpDefer(1); pcPump(); }
    });
  }
  const noDsCache = new Map(), noDsBusy = new Set();
  // Never compiles on the frame: null until the async pipeline lands, and the caller keeps the depth-stencil pass.
  // Built strictly from the captured shader/decl objects on pe.e (never re-resolving numeric shader IDs).
  function getNoDsPipe(pe) {
    const e = pe?.e;
    if (lost || stopped || !pe || !e || !pe.hasDs || pe.usesDs) return null;
    if (e.pNoDs) return e.pNoDs;
    const cacheKey = e.key ? e.key + '|noDs' : null;
    if (cacheKey && noDsCache.has(cacheKey)) return (e.pNoDs = noDsCache.get(cacheKey));
    const busy = cacheKey || e;
    if (!e.raw || !e.vsObj || !e.psObj || !e.dlObj || e.noDsPending || noDsBusy.has(busy)) return null;
    const raw = e.raw.slice();
    raw[2] = GPU_NODS; // strip depth-stencil format
    const d = descOfObjs(raw, 0, e.vsObj, e.psObj, e.dlObj);
    if (!d) return null;
    e.noDsPending = true; noDsBusy.add(busy); pending++;
    createPipe(d.desc).then(p => {
      e.pNoDs = p;
      if (cacheKey) noDsCache.set(cacheKey, p);
    }, err => {
      e.raw = null;                      // refused once: do not ask again every frame
      if (!lost) report(`gpu.js: no-depth pipeline refused, its pass keeps depth: ${err.message}`);
    }).finally(() => { e.noDsPending = false; noDsBusy.delete(busy); pending--; });
    return null;
  }
  function makePipe(h, a) {
    const id = h[a], wa = a + 4;
    if (pipeArr[id]) evictBundlesFor(pipeArr[id].uid);
    const vsObj = getLiveSh(h[wa + D_VS]), psObj = getLiveSh(h[wa + D_PS]), dlObj = getLiveDl(h[wa + D_DECL]);
    if (MF) midOf[id] = vsObj?.mid ? { vs: vsObj.mid, ps: psObj?.mid || globalThis.MID_NONE } : null;
    if (!vsObj || !psObj || !dlObj) {
      note('pipeobj', 'a pipeline names a shader or declaration the renderer does not have');
      if (pipeArr[id] !== undefined) { pipeArr[id] = undefined; livePipes--; }
      return;
    }
    const key = pipeKey(h, a);
    if (key && !pipeUse.has(key)) pipeUse.set(key, Math.round(performance.now()));
    const pre = key && warm.get(key);
    if (pre && pre.p && pre.meta) {
      const pe = { p: pre.p, e: pre, uid: nextUid++, late: false };
      applyPipeMeta(pe, pre.meta, h, wa);
      if (!pre.raw && pre.meta.hasDs && !pre.meta.usesDs) {
        pre.raw = h.slice(a, a + 4 + D_N); pre.vsObj = vsObj; pre.psObj = psObj; pre.dlObj = dlObj;
      }
      if (pipeArr[id] === undefined) livePipes++;
      pipeArr[id] = pe;
      pk.pipes++;
      if (key) pcRecord(key, h, a);
      if (!pktFreshKeys.has(key)) { pk.prehits++; cumStats.prehits++; }
      return;
    }
    if (pre && (pre.promise || pre.defer)) {          // compiling or queued in deferQ: attach slot waiter to content entry
      const pe = { p: null, e: pre, uid: nextUid++, late: true };
      if (pre.meta) applyPipeMeta(pe, pre.meta, h, wa);
      if (!pre.raw) { pre.raw = h.slice(a, a + 4 + D_N); pre.vsObj = vsObj; pre.psObj = psObj; pre.dlObj = dlObj; }
      attachPipeWaiter(pre, pe);
      if (pipeArr[id] === undefined) livePipes++;
      pipeArr[id] = pe;
      pk.pipes++;
      if (key) pcRecord(key, h, a);
      pk.parked++; cumStats.parked = (cumStats.parked || 0) + 1;
      return;
    }
    const d = descOfObjs(h, a, vsObj, psObj, dlObj);
    if (!d) {
      note('pipeobj', 'a pipeline names a shader or declaration the renderer does not have');
      if (pipeArr[id] !== undefined) { pipeArr[id] = undefined; livePipes--; }
      return;
    }
    const { desc } = d;
    const meta = pipeMeta(d);
    const raw = (d.hasDs && !d.usesDs) ? h.slice(a, a + 4 + D_N) : null;
    const e = { key, p: null, promise: null, meta, defer: null, waiters: null, pNoDs: null, noDsPending: false,
      vsObj: raw && vsObj, psObj: raw && psObj, dlObj: raw && dlObj, raw };
    const pe = { p: null, e, uid: nextUid++, late: false };
    applyPipeMeta(pe, meta, h, wa);
    if (pipeArr[id] === undefined) livePipes++;
    pipeArr[id] = pe;
    pk.pipes++;
    if (key) pcRecord(key, h, a);
    if (pipeMode === 'sync') {
      // Strict fallback: if an async pre-warm was unavailable or failed, compile synchronously so zero draws are ever dropped.
      pk.syncFallbacks++; cumStats.syncFallbacks++;
      device.pushErrorScope('validation');
      e.p = pe.p = device.createRenderPipeline(desc);
      if (key) warm.set(key, e);
      device.popErrorScope().then(err => {
        if (err && !lost) {
          if (pipeArr[id] === pe) pe.p = null;
          e.p = null;
          if (key && warm.get(key) === e) warm.delete(key);
          report(`gpu.js: pipeline refused, its draws are skipped: ${err.message}`);
        }
      }, scopeLost);
      return;
    }
    if (key) warm.set(key, e);
    pe.late = true;
    attachPipeWaiter(e, pe);
    pending++;
    e.promise = createPipe(desc, true).then(q => { e.p = q; e.promise = null; settlePipeWaiters(e, q); }, err => {
      e.promise = null;
      if (key && warm.get(key) === e) warm.delete(key);
      settlePipeWaiters(e, null);
      if (!lost) report(`gpu.js: pipeline refused, its draws are skipped: ${err.message}`);
    }).finally(() => pending--);
  }

  // ---- persistent pipeline & shader cache (IndexedDB v2, DXVK state cache by content): every pipeline, shader WGSL
  // and vertex declaration the game creates is recorded by content hash. Keep the shipped order on repeat boots.
  // History outside the seed is eligible only when a matching stage arrives, in spare menu/loading time.
  // opts.pipeCache: false disables it (A/B), 'clear' starts from an empty store.
  const PC_N = 3 + D_TEX;                // words kept: color GF, depth GF, f32 mask, D_* up to the stage block
  function pipeKeyWith(h, a, getSh, getDl) {
    const vs = getSh(h[a + 4 + D_VS]), ps = getSh(h[a + 4 + D_PS]), decl = getDl(h[a + 4 + D_DECL]);
    if (!vs || !ps || !decl) return null;
    const w = Array.from(h.subarray(a + 1, a + 1 + PC_N));
    w[3 + D_VS] = w[3 + D_PS] = w[3 + D_DECL] = 0;
    return vs.hash + '|' + ps.hash + '|' + decl.hash + '|' + w.join(',');
  }
  const pipeKey = (h, a) => pipeKeyWith(h, a, getLiveSh, getLiveDl);
  const warm = new Map();                // key -> {p, promise} (p set when compiled; promise set while in-flight)
  const pipeUse = new Map();             // key -> ms of this worker when the game first drew with it (diagDump().pipeUse)
  const pcKnown = new Set(), pcKnownS = new Set(), pcKnownD = new Set(), pcCoveredShaders = new Set();
  const pcNew = [], pcNewS = [], pcNewD = [], pcWait = new Map(), byHash = new Map();
  const pcShadersByHash = new Map(), pcDeclsByHash = new Map();
  let pcDb = null, pcFlush = 0, pcInFlight = 0, packetCompiling = 0, pcSerial = 0;
  const pcQueue = [], pcHistory = [], pcStored = [];
  // The player's own chapter seeds: scene -> ids (fnv of the pipeline key) of what was DRAWN in it. A returning player compiles the
  // chapter being loaded, not every chapter ever visited. A database of its own: the pipeline store keeps its version.
  const scOwn = new Map(), scDirty = new Set(), scById = new Map(), keyId = k => fnv(k).toString(36);
  let scDb = null, scNo = 0, scSet = null, scTimer = 0;
  function scFlush() {
    scTimer = 0;
    if (!scDb || !scDirty.size) return;
    try { const st = scDb.transaction(['c'], 'readwrite').objectStore('c'); for (const n of scDirty) st.put([...scOwn.get(n)], n); scDirty.clear(); } catch {}
  }
  function scDrawn(pe) {                 // first draw of this pipeline since the scene began
    pe.scn = scNo; if (pe.e) pe.e.scn = scNo;
    const k = pe.e?.key;
    if (!scSet || !k) return;
    const id = keyId(k);
    if (scSet.has(id)) return;
    scSet.add(id); scDirty.add(pcScene2);
    if (!scTimer) scTimer = setTimeout(scFlush, 1000);
  }
  let pcScene2 = '';                     // the chapter the game is in, whether or not it has a file
  function scEnter(name) { if (name === pcScene2) return; pcScene2 = name; scNo++; if (!(scSet = scOwn.get(name))) scOwn.set(name, scSet = new Set()); }
  // Don't build semantic and draw-table variants of every prior chapter's shaders at startup.
  function pcShader(h) {
    const sv = pcShadersByHash.get(h);
    if (!sv || sv.mods) return sv;
    const sh = pcShaderOf(h, sv);
    pcShadersByHash.set(h, sh);
    return sh;
  }
  const idb = (r) => new Promise((ok, no) => { r.onsuccess = () => ok(r.result); r.onerror = () => no(r.error); });
  if (opts.pipeCache !== false && typeof indexedDB !== 'undefined') {
    try {
      // v3 purges obsolete v2 records (pre-GF_R32F 31-word keys that had 0% hit rate and wasted ~16s compiling at boot).
      const open = indexedDB.open('rn-gpu-pipes', 3);
      open.onupgradeneeded = ev => {
        const db = open.result;
        if (ev.oldVersion < 3) {
          for (const n of ['p', 's', 'd']) if (db.objectStoreNames.contains(n)) db.deleteObjectStore(n);
        }
        if (!db.objectStoreNames.contains('p')) db.createObjectStore('p');
        if (!db.objectStoreNames.contains('s')) db.createObjectStore('s');
        if (!db.objectStoreNames.contains('d')) db.createObjectStore('d');
      };
      pcDb = await idb(open);
      if (opts.pipeCache === 'clear') {
        const tx = pcDb.transaction(['p', 's', 'd'], 'readwrite');
        tx.objectStore('p').clear(); tx.objectStore('s').clear(); tx.objectStore('d').clear();
        await new Promise((ok, no) => { tx.oncomplete = ok; tx.onerror = () => no(tx.error); });
      }
      const tx = pcDb.transaction(['p', 's', 'd'], 'readonly');
      const [pKeys, pVals, sKeys, sVals, dKeys, dVals] = await Promise.all([
        idb(tx.objectStore('p').getAllKeys()), idb(tx.objectStore('p').getAll()),
        idb(tx.objectStore('s').getAllKeys()), idb(tx.objectStore('s').getAll()),
        idb(tx.objectStore('d').getAllKeys()), idb(tx.objectStore('d').getAll()),
      ]);
      for (let i = 0; i < sKeys.length; i++) {
        pcKnownS.add(sKeys[i]);
        pcShadersByHash.set(sKeys[i], sVals[i]);
      }
      for (let i = 0; i < dKeys.length; i++) {
        const h = dKeys[i], dv = dVals[i];
        pcKnownD.add(h);
        dv.hash = h;
        pcDeclsByHash.set(h, dv);
      }
      const order = pKeys.map((_, i) => i).sort((x, y) => (pVals[x].n ?? 1e9) - (pVals[y].n ?? 1e9));
      for (const i of order) {
        pcStored.push([pKeys[i], pVals[i]]);
        pcSerial = Math.max(pcSerial, (pVals[i].n ?? -1) + 1);
      }
      try {
        const o2 = indexedDB.open('rn-gpu-scenes', 1);
        o2.onupgradeneeded = () => o2.result.createObjectStore('c');
        scDb = await idb(o2);
        if (opts.pipeCache === 'clear') await idb(scDb.transaction(['c'], 'readwrite').objectStore('c').clear());
        const st = () => scDb.transaction(['c'], 'readonly').objectStore('c'), [n, v] = await Promise.all([idb(st().getAllKeys()), idb(st().getAll())]);
        n.forEach((x, i) => scOwn.set(x, new Set(v[i])));
      } catch { scDb = null; }
      report(`gpu.js: pipeline cache: ${pKeys.length} pipelines (${sKeys.length} shaders, ${dKeys.length} decls), own lists of ${scOwn.size} chapters`);
    } catch (e) { pcDb = null; report('gpu.js: pipeline cache unavailable: ' + (e?.message || e)); }
  }
  // opts.pipeSeed: records shipped with the build ([key, {vs, ps, decl, w}] from pipesExport() of earlier runs, DXVK's
  // shipped state cache): a first session compiles them at load too. The keys are content hashes, so they hold on any
  // machine running the same shader translation.
  // A full seed ({v: 1, p, s, d} from seedExport()) also carries the shader WGSL and declarations, so nothing waits for the
  // game's shaders. Its first `core` pipelines (tools/gpu/seed_rank.mjs: what recorded sessions drew with, most shared first)
  // compile in that order, then the rest; a seed without `core` is all core. Only the order changes: compiling fewer at a
  // time on 4 threads (2 at boot, 1 in play) lost 3.4x the draws with a modelled slow compiler (docs/sota/003-gpu-dawn-heap.md).
  const pcRest = [];                     // seeded pipelines outside the core, in seed order
  // Chapters share little (72 of 762 pipelines between 1 and 2), and a weak machine cannot compile every chapter's during its boot. So each
  // chapter has a seed of its own, <seed>.<scene>.json (tools/gpu/seed_scenes.mjs), named in seed.scenes: setScene() reads it when the game
  // starts to load that chapter. Its pipelines go first and, with a slow compiler, nothing else speculative compiles
  // from then on, unless seed.part names it: a file from a session that entered the chapter late lacks what earlier chapters had drawn.
  let seeded = 0, seededBoot = 0;
  const seedFull = opts.pipeSeed && !Array.isArray(opts.pipeSeed) ? opts.pipeSeed : null;
  const seedEntries = x => Array.isArray(x) ? x : (x ? Object.entries(x) : []);
  const compatHash = new Map();          // compatibility mode: seed shader hash -> hash of the text this device runs
  function seedParts(seed) {
    for (const [h, sv] of seedEntries(seed.s)) {
      // The seed was recorded on a core device. parseShader hashes the text after shaderText, which may rewrite pixel
      // shaders: without the same rewrite here those seeded pipelines never match the game's.
      const code = shaderText(sv.code, !!sv.isPs), hh = code === sv.code ? h : shaderHash(sv.isPs, sv.inputs, code);
      if (hh !== h) compatHash.set(h, hh);
      if (!pcShadersByHash.has(hh)) pcShadersByHash.set(hh, { ...sv, code });      // a lost device reads the seed again
    }
    for (const [h, dv] of seedEntries(seed.d)) if (!pcDeclsByHash.has(h)) { dv.hash = h; pcDeclsByHash.set(h, dv); }
  }
  function seedPipe(k0, v0) {
    const vs = compatHash.get(v0.vs) || v0.vs, ps = compatHash.get(v0.ps) || v0.ps;
    return { k: compatHash.size ? [vs, ps, v0.decl, k0.slice(k0.lastIndexOf('|') + 1)].join('|') : k0, v: { ...v0, vs, ps, w: Uint32Array.from(v0.w) } };
  }
  if (seedFull) seedParts(seedFull);
  const coreN = seedFull?.core ?? (seedFull?.p || opts.pipeSeed || []).length;
  let nth = 0;
  for (const [k0, v0] of (seedFull ? seedFull.p : opts.pipeSeed) || []) {
    const { k, v } = seedPipe(k0, v0), { vs, ps } = v;
    const isCore = nth++ < coreN;
    if (pcKnown.has(k)) continue;
    seeded++;
    if (isCore) { if (pcAdd(k, v)) seededBoot++; continue; }
    if (v.w.length !== PC_N) continue;
    // missing: 1 = the first of its shaders to arrive moves it to the front of pcRest. The host sends a shader with the first
    // draw that uses it (host/d3d9.c shader_use): too late for that draw, in time for other pipelines of the same shader.
    const r = { key: k, ...v, missing: 1, boot: true, rest: true };
    pcKnown.add(k); pcCoveredShaders.add(vs); pcCoveredShaders.add(ps); pcRest.push(r);
    for (const hh of [vs, ps]) { let l = pcWait.get(hh); if (!l) pcWait.set(hh, l = []); l.push(r); }
  }
  if (seeded) report(`gpu.js: pipeline cache: ${seeded} pipelines seeded (${seededBoot} core first, ${pcRest.length} to follow)`);
  const baseKeys = new Set(pcKnown);     // the shipped base seed, before the player's own history joins (trimWarm)
  // Register history last so even an old DB containing the entire seed cannot displace the core.
  // The host sends a stage on use. One stage is a hint for its siblings, never a reason to compile
  // unrelated chapters. packetPipes still starts actual misses immediately and owns their warm entries.
  const scTagged = new Set(); for (const l of scOwn.values()) for (const id of l) scTagged.add(id);
  if (scOwn.size) for (const [k0, v0] of (seedFull ? seedFull.p : opts.pipeSeed) || []) { const { k, v } = seedPipe(k0, v0); scById.set(keyId(k), [k, v]); }
  for (const [key, v] of pcStored) {
    if (v.w?.length === PC_N && scTagged.has(keyId(key))) { scById.set(keyId(key), [key, v]); pcKnown.add(key); continue; }
    if (pcKnown.has(key) || v.w?.length !== PC_N) continue;
    if (!pcShadersByHash.has(v.vs) || !pcShadersByHash.has(v.ps) || !pcDeclsByHash.has(v.decl)) continue;
    pcKnown.add(key);
    const r = { key, ...v, missing: 1, boot: true, history: true };
    for (const hh of [v.vs, v.ps]) { let l = pcWait.get(hh); if (!l) pcWait.set(hh, l = []); l.push(r); }
  }
  pcStored.length = 0;
  // Each chapter leaves hundreds of pipelines behind and nothing ever dropped them (4,098-8,850 held after 45 minutes). When the game
  // loads another chapter, those not drawn since before the chapter that just ended go, except the shipped base seed (a fixed set), what
  // the new chapter's list names (`keep`) and everything a live pipeline id still uses. One that comes back compiles like a new one.
  let trimmedAt = 0;
  function trimWarm(keep) {
    if (trimmedAt === scNo) return;
    trimmedAt = scNo;
    const live = new Set();
    for (const pe of pipeArr) if (pe) live.add(pe.e);
    let n = 0;
    for (const [k, e] of warm) {
      if (e.scn === undefined) e.scn = scNo - 1;       // made during the chapter that just ended (or before the first one)
      if (e.scn >= scNo - 1 || !e.p || e.noDsPending || live.has(e) || baseKeys.has(k) || keep?.has(k)) continue;
      warm.delete(k); noDsCache.delete(k + '|noDs'); n++;
    }
    cumStats.warmTrimmed = (cumStats.warmTrimmed || 0) + n;
    if (n) report(`gpu.js: ${n} pipelines of earlier chapters dropped, ${warm.size} kept`);
  }
  // The game started to load scene `name` ('m01'..'m15', 'free'). Resolves to how many pipelines it still has to compile (-1: nothing known).
  async function setScene(name, guess = false) {
    if (!guess) scEnter(name);
    const own = scOwn.get(name), ownN = own ? own.size : 0, filed = !!(opts.sceneSeed && seedFull?.scenes?.includes(name));
    if (lost || stopped || (guess && pcScene)) return -1;
    if (name === pcScene) { if (!guess) pcGuess = false; return -1; }
    if (!filed && !ownN) {     // a chapter without a seed: the wrong guess goes last and the base seed goes on
      if (!guess && pcScene) { pcRest.push(...pcQueue.splice(0)); pcScene = ''; pcGuess = false; pcPump(); }
      if (!guess) trimWarm();
      return -1;
    }
    pcScene = name; pcGuess = guess; pcOnly = (filed && !seedFull.part?.includes(name)) || ownN >= 100;
    let seed = null;
    const mineIds = ownN ? [...own] : [];
    if (filed) try { const r = await fetch(`${opts.sceneSeed}.${name}.json`); if (r.ok) seed = await r.json(); } catch {}
    if (!seed && mineIds.length) seed = { p: [], s: [], d: [] };
    if (!seed || lost || stopped || name !== pcScene) { if (!seed && name === pcScene) { pcScene = ''; if (!guess) trimWarm(); } return -1; }      // a later scene won
    seedParts(seed);
    const mine = new Map(), listed = new Set();          // still to compile; all it names, compiled or not
    for (const id of mineIds) { const r = scById.get(id); if (r) listed.add(r[0]); if (r && !warm.has(r[0]) && pcShadersByHash.has(r[1].vs) && pcShadersByHash.has(r[1].ps) && pcDeclsByHash.has(r[1].decl)) mine.set(r[0], r[1]); }
    for (const [k0, v0] of seed.p) { const { k, v } = seedPipe(k0, v0); listed.add(k); if (!warm.has(k) && v.w.length === PC_N) mine.set(k, v); }
    for (const q of [pcQueue, pcRest]) { const l = q.filter(r => !mine.has(r.key)); q.length = 0; for (const r of l) q.push(r); }
    if (pcQueue.length) pcRest.unshift(...pcQueue.splice(0));
    for (const [k, v] of mine) pcAdd(k, v);
    bipartiteOrderQueue(pcQueue);
    if (!guess) trimWarm(listed);
    report(`gpu.js: scene ${name}: ${mine.size} pipelines (${mineIds.length} in the player's own list, ${seed.p.length} in the file) left to compile while ${pcGuess ? 'the menu is up' : 'it loads'}`);
    pcPump();
    return mine.size;
  }
  // The menu's idle cores compile the chapter the player most likely enters, so its load does not have to.
  const guessScene = () => { if (opts.sceneGuess) setScene(opts.sceneGuess, true); };
  function pcShaderOf(h, sv) {
    return { isPs: !!sv.isPs, code: sv.code, inputs: Array.from(sv.inputs), texMask: sv.texMask,
      cubeMask: sv.cubeMask, cmpMask: sv.cmpMask, volMask: sv.volMask, mods: new Map(), dtMods: new Map(), hash: h,
      sem: sv.isPs ? semAnalyzePs(sv.code) : null,
      dtCode: (useBundle && sv.isPs) ? dtWgsl(sv.code, true) : undefined };
  }
  function pcAdd(key, v) {
    if (v.w && v.w.length !== PC_N) return false;
    const r = { key, ...v, missing: 3 };
    pcKnown.add(key);
    pcCoveredShaders.add(r.vs);
    pcCoveredShaders.add(r.ps);
    // If shader WGSL and decl are already in the persistent store, start compiling immediately during boot!
    if (pcShadersByHash.has(r.vs) && pcShadersByHash.has(r.ps) && pcDeclsByHash.has(r.decl)) {
      r.boot = true;
      pcQueue.push(r);
      return true;
    }
    for (const hh of [r.vs, r.ps, r.decl]) { let l = pcWait.get(hh); if (!l) pcWait.set(hh, l = []); l.push(r); }
    return false;
  }
  // Every recorded pipeline, as opts.pipeSeed takes them.
  async function pipesExport() {
    if (!pcDb) return [];
    const st = () => pcDb.transaction('p').objectStore('p');
    const [keys, vals] = await Promise.all([idb(st().getAllKeys()), idb(st().getAll())]);
    return keys.map((k, i) => [k, { vs: vals[i].vs, ps: vals[i].ps, decl: vals[i].decl, w: Array.from(vals[i].w) }]);
  }
  // The whole persistent store as one shippable seed (opts.pipeSeed / ?pipeseed=<url>): pipelines, shader WGSL, decls.
  async function seedExport() {
    await flushPipeCache();
    if (!pcDb) return null;
    const all = async n => {
      const st = () => pcDb.transaction(n).objectStore(n);
      const [k, v] = await Promise.all([idb(st().getAllKeys()), idb(st().getAll())]);
      return k.map((x, i) => [x, v[i]]);
    };
    const [p, s, d] = await Promise.all([all('p'), all('s'), all('d')]);
    p.sort((x, y) => (x[1].n ?? 1e9) - (y[1].n ?? 1e9));            // first-use order: what boot compiles first
    return { v: 1, p: p.map(([k, r]) => [k, { vs: r.vs, ps: r.ps, decl: r.decl, w: Array.from(r.w), n: r.n }]),
      s: s.map(([h, r]) => [h, { ...r, inputs: Array.from(r.inputs) }]), d };
  }
  function flushPipeCache() {
    scFlush();
    if (pcFlush) { clearTimeout(pcFlush); pcFlush = 0; }
    const bP = pcNew.splice(0), bS = pcNewS.splice(0), bD = pcNewD.splice(0);
    if (!pcDb || (!bP.length && !bS.length && !bD.length)) return Promise.resolve();
    try {
      const tx = pcDb.transaction(['p', 's', 'd'], 'readwrite');
      const stP = tx.objectStore('p'), stS = tx.objectStore('s'), stD = tx.objectStore('d');
      for (const [k, v] of bP) stP.put(v, k);
      for (const [k, v] of bS) stS.put(v, k);
      for (const [k, v] of bD) stD.put(v, k);
      return new Promise(ok => { tx.oncomplete = ok; tx.onerror = ok; tx.onabort = ok; });
    } catch { return Promise.resolve(); }
  }
  if (typeof window !== 'undefined') window.addEventListener('pagehide', () => { flushPipeCache(); });
  if (typeof document !== 'undefined') document.addEventListener('visibilitychange', () => { if (document.hidden) flushPipeCache(); });
  function pcRecord(key, h, a) {
    if (!pcDb || pcKnown.has(key)) return;
    pcKnown.add(key);
    const vs = shaders.get(h[a + 4 + D_VS]), ps = shaders.get(h[a + 4 + D_PS]), decl = decls.get(h[a + 4 + D_DECL]);
    if (!vs || !ps || !decl) return;
    pcCoveredShaders.add(vs.hash);
    pcCoveredShaders.add(ps.hash);
    pcNew.push([key, { vs: vs.hash, ps: ps.hash, decl: decl.hash, w: h.slice(a + 1, a + 1 + PC_N), n: pcSerial++ }]);
    for (const sh of [vs, ps]) {
      if (!pcKnownS.has(sh.hash)) {
        pcKnownS.add(sh.hash);
        pcNewS.push([sh.hash, { isPs: sh.isPs ? 1 : 0, code: sh.code, inputs: Array.from(sh.inputs),
          texMask: sh.texMask, cubeMask: sh.cubeMask, cmpMask: sh.cmpMask, volMask: sh.volMask }]);
      }
    }
    if (!pcKnownD.has(decl.hash)) {
      pcKnownD.add(decl.hash);
      pcNewD.push([decl.hash, decl.map(e => ({ stream: e.stream, offset: e.offset, type: e.type, usage: e.usage, index: e.index }))]);
    }
    if (!pcFlush) pcFlush = setTimeout(() => { flushPipeCache(); }, 250);
  }
  // A shader or declaration with this content now has id `id`: records that were waiting only for it compile now.
  function pcArrive(hash, id) {
    byHash.set(hash, id);
    const l = pcWait.get(hash);
    if (!l) return;
    const soon = [];
    for (const r of l) if (--r.missing === 0) (r.history ? pcHistory : r.rest ? soon : pcQueue).push(r);   // a pcRest record reaches 0 on its first stage only
    if (soon.length) pcRest.unshift(...soon);      // its later copy finds the key in `warm` and is skipped
    pcWait.delete(hash);
    pcPump();
  }
  // Safari up to 27.2 compiles createRenderPipelineAsync on the one queue that also runs every submit (bugs.webkit.org 324043,
  // fixed in WebKit main 2026-09-13): each frame waits for all the compiles ahead of it, 1-2.5 s with 8 in flight on an
  // iPhone. No version test: an empty submit sent behind n compiles either comes back at once or only after they settle.
  // The probe runs on every browser: a Windows, Linux or Android driver that compiles on the graphics queue shows the same.
  let pcSerialEngine = false, pcProbes = 0, pcProbing = false, pcProbeAt = 0, pcSettled = 0, pcCost = 0, pcResume = 0, pcCpuHot = false;
  const pcIsWk = typeof navigator !== 'undefined' && /AppleWebKit/.test(navigator.userAgent) && !/Chrome|Chromium/.test(navigator.userAgent);
  function setCpuPressure(hot) {
    const h = !!hot;
    if (pcCpuHot === h) return false;
    pcCpuHot = h;
    if (!h && !lost && !stopped) pcPump();
    return true;
  }
  function pcProbe() {
    if (lost || stopped || pcSerialEngine || pcProbing || pcProbes >= 40 || pcInFlight < (opts.perf ? 2 : 4)) return;
    const t = performance.now();
    if (pcProbes && t - pcProbeAt < 500) return;      // spread over the boot: the first compiles can all come from a cache
    pcProbing = true; pcProbes++; pcProbeAt = t;
    const before = pcSettled, ahead = pcInFlight;
    device.queue.submit([]);
    device.queue.onSubmittedWorkDone().then(async () => {
      const ms = performance.now() - t;
      await new Promise(ok => setTimeout(ok, 0));     // WebKit answers this just before the compiles it waited for, in one batch: count after it
      pcProbing = false;
      if (lost || stopped) return;
      if (ms > 25 && pcSettled - before >= ahead - 1) {
        pcSerialEngine = true;
        report(`gpu.js: this browser holds frames while it compiles (${ms | 0} ms behind ${ahead} pipelines): they go through web/pipe_helper.js from here on`);
      }
    }, () => { pcProbing = false; });
  }
  const PC_BOOT_MS = 4;
  let compileMs = 0;                          // what one pipeline costs here, in-flight neighbours included (recent average)
  const costSeen = ms => { compileMs = compileMs ? compileMs * .8 + ms * .2 : ms; };
  const slowCompiler = () => !!(opts.perf || opts.toyotaShadows) && compileMs > 60;
  const SCENE_SLOW = opts.sceneSlow || 2;      // compiles at once while a chapter loads on a slow compiler: at 50 Mbit/s 4 cost the load 4 s, 2 cost 2 (play_compile_test)
  let pcScene = '', pcOnly = true, pcGuess = false;     // pcOnly: this scene's file is whole, nothing else needs to compile. pcGuess: pcScene is opts.sceneGuess (the last chapter played, 'm01' for a new player), not yet what the game loads
  let pcBootT0 = 0, pcBootN = 0, pcBootHeld = false;
  function pcPump() {
    if (lost || stopped) return;
    // Before frame 1 nothing is rendering yet, so saturate the browser's async compiler during boot
    // (cuts Chrome boot pre-warm ~3.3x and keeps WebKit's IPC pipeline full); throttle to 8 once live.
    // Live, Metal's shader frontend runs at most 2 compiles per process (opus_lit.md F2): every speculative compile in
    // flight delays a pipeline the current frame needs (opus_lit F3: 121 ms with 0 ahead, 422 ms with 8).
    // CPU pressure serious/critical: pause speculative pre-warm. Not a loading chapter's own: a weak computer is under pressure all the time.
    const sceneLoads = !!pcScene && pcQueue.length > 0 && lastFrameDraws < 100;
    if (!firstFrame && pcCpuHot && !sceneLoads) return;
    const critBusy = critPending || packetCompiling || deferActive > 0 || deferQ.length > 0;
    const inMenuOrLoad = firstFrame || (lastFrameDraws < 100 && !critBusy);
    // A slow compiler (pcBootHeld) gets 8 at a time in menus: about one per core, more only makes the menu's own pipelines wait.
    let limit = inMenuOrLoad ? (pcIsWk || pcBootHeld ? 8 : (firstFrame ? 64 : 32)) : (critBusy ? SPEC_LIVE : SPEC_IDLE);
    // Low-end: Intel / AMD / Mali compilers stall under dozens of speculative compiles at once.
    if (opts.toyotaShadows || opts.perf) limit = inMenuOrLoad ? (pcScene && pcOnly && slowCompiler() ? SCENE_SLOW : 4) : (critBusy ? 0 : 1);
    // Boot pre-warm must never delay the first picture. The first 16 compiles price this machine: where one costs over
    // PC_BOOT_MS (every Windows PC, a Mac with a cold cache), the rest wait until a picture is on screen. The pipelines the
    // first frames draw with do not wait: makePipe compiles what it needs itself.
    if (firstFrame && !pcIsWk && opts.bootHold !== false) {
      if (pcBootHeld) return;
      // Count completions too. Refilling each slot during the sample would admit 31 jobs before the verdict.
      if (pcBootN < 16) limit = Math.min(limit, 16 - pcBootN);
    }
    // At most one history compile outstanding. Never move the backlog into driving.
    const historyIdle = !firstFrame && inMenuOrLoad && !critBusy && pcHistory.length;
    // The helpers compile beside the frames: keep each busy with one waiting behind it. pcCost there is mostly the wait in their queue, not work.
    if (beside()) limit = inMenuOrLoad ? 2 * HELPERS : critBusy ? 0 : 1;
    if (pcSerialEngine && helper === false) {
      // One in flight compiles as many per second as eight here. Once frames are on screen, rest between two compiles for a
      // multiple of what the last one cost, so pre-warm takes at most 1/4 of the queue in menus and 1/12 in play.
      limit = !firstFrame && critBusy ? 0 : 1;
      const wait = firstFrame ? 0 : pcResume + pcCost * (inMenuOrLoad ? 3 : 11) - performance.now();
      if (limit === 0 || wait > 1) {
        if (!pcTimer && (pcQueue.length + pcRest.length || historyIdle)) pcTimer = setTimeout(() => { pcTimer = 0; pcPump(); }, Math.max(16, Math.min(wait, 3000)));
        return;
      }
    } else if (!beside() && !firstFrame && (opts.perf || opts.toyotaShadows) && pcCost > 60 && !(pcScene && inMenuOrLoad && pcQueue.length)) {
      // Slow background compiler (Windows DXC on Intel gen-9: 500-3700 ms/pipe): rest between speculative compiles
      // during play so background pre-warm never pins a CPU core or starves driving frames. Fast Metal (<60 ms) is unaffected.
      const wait = pcResume + Math.min(pcCost * 2, 2000) - performance.now();
      if (wait > 1) {
        if (!pcTimer && (pcQueue.length + pcRest.length || historyIdle)) pcTimer = setTimeout(() => { pcTimer = 0; pcPump(); }, Math.max(16, Math.min(wait, 2000)));
        return;
      }
    }
    while (pcInFlight < limit) {
      // High-priority real cached/seeded pipelines always run before low-priority speculative stage warm-ups;
      // defer speculative stage warm-ups until after Frame 1 is on screen so boot never waits behind throwaway compiles.
      if (!firstFrame && (packetCompiling || (deferQ.length && deferActive >= DEFER_MAX))) break; // critical compiles first
      const r = pcQueue.shift() || (pcScene && pcOnly && !beside() && !(pcGuess && inMenuOrLoad) && (pcBootHeld || slowCompiler()) ? null : pcRest.shift() || (historyIdle && !pcInFlight && pcHistory.shift()));
      if (!r) break;
      if (warm.has(r.key)) continue;
      const w = new Uint32Array(1 + 3 + D_N);
      w.set(r.w, 1);
      let d = null, vsObj = null, psObj = null, dlObj = null;
      if (r.boot) {
        vsObj = pcShader(r.vs); psObj = pcShader(r.ps); dlObj = pcDeclsByHash.get(r.decl);
        if (!vsObj || !psObj || !dlObj) continue;
        w[4 + D_VS] = 1; w[4 + D_PS] = 2; w[4 + D_DECL] = 1;
        d = descOfWith(w, 0, id => (id === 1 ? vsObj : id === 2 ? psObj : null), id => (id === 1 ? dlObj : null));
      } else {
        w[4 + D_VS] = byHash.get(r.vs); w[4 + D_PS] = byHash.get(r.ps); w[4 + D_DECL] = byHash.get(r.decl);
        if (pipeKey(w, 0) !== r.key) continue;                    // an id was reused for other content meanwhile
        vsObj = typeof shaders !== 'undefined' ? shaders.get(w[4 + D_VS]) : null;
        psObj = typeof shaders !== 'undefined' ? shaders.get(w[4 + D_PS]) : null;
        dlObj = typeof decls !== 'undefined' ? decls.get(w[4 + D_DECL]) : null;
        d = descOf(w, 0);
      }
      if (!d) continue;
      const keepRaw = (d.hasDs && !d.usesDs);
      const e = { key: r.key, p: null, promise: null, meta: pipeMeta(d), defer: null, waiters: null,
        pNoDs: null, noDsPending: false, vsObj: keepRaw ? vsObj : null, psObj: keepRaw ? psObj : null, dlObj: keepRaw ? dlObj : null, raw: keepRaw ? w : null };
      warm.set(r.key, e);
      pcInFlight++;
      pk.prewarm++;
      if (r.boot) cumStats.bootPrewarm++;
      const t0 = performance.now();
      if (pcInFlight === 1 && !pcBootHeld && (pcBootN < 16 || t0 - pcResume > 1)) { pcBootT0 = t0; pcBootN = 0; }   // from idle: the gap is not compile time
      e.promise = createPipe(d.desc).then(p => { e.p = p; e.promise = null; if (typeof settlePipeWaiters === 'function') settlePipeWaiters(e, p); }, () => {
        e.promise = null;
        if (warm.get(r.key) === e) warm.delete(r.key);
        if (typeof settlePipeWaiters === 'function') settlePipeWaiters(e, null);
      }).finally(() => {
        pcInFlight--; pcSettled++;
        if (firstFrame && !pcBootHeld && !pcIsWk && opts.bootHold !== false && ++pcBootN >= 16 && (performance.now() - pcBootT0) / pcBootN > PC_BOOT_MS) {
          pcBootHeld = true; cumStats.bootHeldAt = pcBootN;
          report(`gpu.js: ${((performance.now() - pcBootT0) / pcBootN).toFixed(1)} ms a pipeline: pre-warm waits for the first picture`);
        }
        pcResume = performance.now(); pcCost = pcResume - t0; costSeen(pcCost);
        // seed drain clock: bootDone of bootPrewarm settled, the last at bootDoneMs (this worker's performance.now())
        if (r.boot) {
          cumStats.bootDone = (cumStats.bootDone || 0) + 1; cumStats.bootDoneMs = Math.round(performance.now());
          if (!IS_WEBKIT && (cumStats.bootDone % 150 === 0 || (pcQueue.length === 0 && pcInFlight === 0))) {
            // Trim stale modules beyond 32 most recent and sweep Oilpan
            while (modCache.size > 32) { const k = modCache.keys().next().value; modBytes -= modCache.get(k).n; modCache.delete(k); oilpanDirty++; }
            if (pcQueue.length === 0 && pcInFlight === 0) { modCache.clear(); modBytes = 0; oilpanSweep(true); }
            else oilpanSweep(false);
          }
        }
        if (!lost && !stopped) pcPump();
      });
    }
    pcProbe();
  }
  // Pipelines that share a shader compile one after another, so few modules are alive at a time: with 32 kept, the 1,012 pipelines of
  // the shipped seed build 707 modules instead of 1,408. Not on WebKit, which keeps its modules anyway.
  function bipartiteOrderQueue(q) {
    if (IS_WEBKIT || q.length < 16) return;
    const n = q.length, rem = new Map(), adj = new Map();
    for (let i = 0; i < n; i++) {
      const r = q[i];
      for (const s of [r.vs, r.ps]) {
        if (!s) continue;
        rem.set(s, (rem.get(s) || 0) + 1);
        let a = adj.get(s); if (!a) adj.set(s, a = []); a.push(i);
      }
    }
    const done = new Uint8Array(n), live = new Set(), out = [];
    for (let dc = 0; dc < n; dc++) {
      let best = -1, bestScore = 1e9;
      const cands = new Set();
      for (const s of live) for (const pi of adj.get(s)) if (!done[pi]) cands.add(pi);
      if (cands.size === 0) {
        let minDeg = 1e9, minS = null;
        for (const [s, cnt] of rem) if (cnt > 0 && cnt < minDeg) { minDeg = cnt; minS = s; }
        if (minS !== null) for (const pi of adj.get(minS)) if (!done[pi]) cands.add(pi);
      }
      for (const pi of cands) {
        let delta = 0, degSum = 0;
        const r = q[pi];
        for (const s of [r.vs, r.ps]) {
          if (!s) continue;
          if (!live.has(s)) delta += 100;
          if (rem.get(s) === 1) delta -= 120;
          degSum += rem.get(s);
        }
        const sc = delta + degSum * 0.1;
        if (sc < bestScore) { bestScore = sc; best = pi; }
      }
      if (best < 0) break;
      done[best] = 1; out.push(q[best]);
      for (const s of [q[best].vs, q[best].ps]) {
        if (!s) continue;
        live.add(s);
        const cnt = rem.get(s) - 1; rem.set(s, cnt);
        if (cnt === 0) live.delete(s);
      }
    }
    if (out.length === n) { q.length = 0; for (let i = 0; i < n; i++) q.push(out[i]); }
  }
  bipartiteOrderQueue(pcQueue);
  // Kick off boot-time async pipeline pre-warming immediately (overlaps WASM boot & SDS loading before frame 1!).
  if (pcQueue.length || pcRest.length) pcPump();

  // ---- clears and blits (internal pipelines) ----------------------------------------------------------------------
  const clearMod = device.createShaderModule({ code: `
    struct U { color: vec4f, z: f32 };
    @group(0) @binding(0) var<uniform> u: U;
    @vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
      return vec4f(vec2f(f32((i << 1u) & 2u), f32(i & 2u)) * 2.0 - 1.0, u.z, 1.0);
    }
    @fragment fn fs() -> @location(0) vec4f { return u.color; }
    @fragment fn fs_none() {}` });
  const RING = 1024;
  const ring = device.createBuffer({ size: 256 * RING, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
  const ringBgl = device.createBindGroupLayout({ entries: [{ binding: 0, visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT,
    buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 32 } }] });
  const ringBind = device.createBindGroup({ layout: ringBgl, entries: [{ binding: 0, resource: { buffer: ring, size: 32 } }] });
  const syncPipes = [], syncMade = key => { if (syncPipes.length < 50) syncPipes.push([Math.round(performance.now()), key]); };
  const clearPipes = new Map();
  const clearDesc = (cfmt, dfmt, flags) => ({ layout: device.createPipelineLayout({ bindGroupLayouts: [ringBgl] }),
    vertex: { module: clearMod, entryPoint: 'vs' },
    fragment: { module: clearMod, entryPoint: cfmt ? 'fs' : 'fs_none', targets: cfmt ? [{ format: cfmt, writeMask: flags & 1 ? GPUColorWrite.ALL : 0 }] : [] },
    depthStencil: dfmt ? { format: dfmt, depthWriteEnabled: !!(flags & 2), depthCompare: 'always',
      stencilFront: { compare: 'always', passOp: flags & 4 ? 'replace' : 'keep' }, stencilBack: { compare: 'always', passOp: flags & 4 ? 'replace' : 'keep' },
      stencilWriteMask: flags & 4 ? 0xff : 0 } : undefined });
  function clearPipe(cfmt, dfmt, flags) {
    const key = `${cfmt}|${dfmt}|${flags & 7}`;
    let p = clearPipes.get(key);
    if (!p) { syncMade(key); clearPipes.set(key, p = device.createRenderPipeline(clearDesc(cfmt, dfmt, flags))); }
    return p;
  }
  const blitMod = device.createShaderModule({ code: `
    struct U { src: vec4f };
    @group(0) @binding(0) var<uniform> u: U;
    @group(1) @binding(0) var smp: sampler;
    @group(1) @binding(1) var tex: texture_2d<f32>;
    @group(1) @binding(2) var dtex: texture_2d<f32>;   // a depth view: compatibility mode forbids textureLoad on texture_depth_2d
    struct V { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
    @vertex fn vs(@builtin(vertex_index) i: u32) -> V {
      let q = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
      return V(vec4f(q * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0), u.src.xy + q * u.src.zw);
    }
    @fragment fn fs(v: V) -> @location(0) vec4f { return textureSampleLevel(tex, smp, v.uv, 0.0); }
    @fragment fn fs_depth(v: V) -> @builtin(frag_depth) f32 { return textureLoad(dtex, vec2i(v.pos.xy), 0).r; }` });
  const blitBgl = device.createBindGroupLayout({ entries: [
    { binding: 0, visibility: GPUShaderStage.FRAGMENT, sampler: { type: 'filtering' } },
    { binding: 1, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'float' } },
    { binding: 2, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'unfilterable-float' } }] });
  const blitBglU = device.createBindGroupLayout({ entries: [
    { binding: 0, visibility: GPUShaderStage.FRAGMENT, sampler: { type: 'non-filtering' } },
    { binding: 1, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'unfilterable-float' } },
    { binding: 2, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: 'unfilterable-float' } }] });
  const blitPipes = new Map();
  const blitDesc = (fmt, depth, unf) => ({ layout: device.createPipelineLayout({ bindGroupLayouts: [ringBgl, unf ? blitBglU : blitBgl] }),
    vertex: { module: blitMod, entryPoint: 'vs' },
    fragment: { module: blitMod, entryPoint: depth ? 'fs_depth' : 'fs', targets: depth ? [] : [{ format: fmt }] },
    depthStencil: depth ? { format: fmt, depthWriteEnabled: true, depthCompare: 'always' } : undefined });
  function blitPipe(fmt, depth, unf) {
    const key = `${fmt}|${depth}|${unf}`;
    let p = blitPipes.get(key);
    if (!p) { syncMade(key); blitPipes.set(key, p = device.createRenderPipeline(blitDesc(fmt, depth, unf))); }
    return p;
  }
  // A synchronous pipeline holds every picture while it compiles. The variants play asks for are made ahead, async; one that is not in
  // this list still compiles at once, so nothing is ever left out, and cacheStats().syncPipes names it.
  for (const [map, desc, keys] of [[clearPipes, clearDesc, [['bgra8unorm', 'depth24plus-stencil8', 4], ['bgra8unorm', 'depth24plus-stencil8', 6]]], [blitPipes, blitDesc, [['bgra8unorm', false, false]]]])
    for (const k of keys) device.createRenderPipelineAsync(desc(...k)).then(p => { const key = k.join('|'); if (!map.has(key)) map.set(key, p); }, () => {});
  const linear = device.createSampler({ magFilter: 'linear', minFilter: 'linear' }), nearest = device.createSampler();

  // ---- encoder, passes, Storage Draw-Table & Cached GPURenderBundle (MTLIndirectCommandBuffer) ---------------
  // writeTexture/writeBuffer run at queue time, before the encoder still being recorded: a resource changed after a draw
  // that used it ends the encoder first (img.used / buf.used = the encoder's number).
  // Pass state: what the open pass last had set (compared per draw, numbers only).
  const ps_ = { enc: null, preEnc: null, encN: 1, pass: null, rt: null, rtl: 0, ds: null, srgb: 0, rtId: -1, dsId: -1, draws: 0, ringN: 0,
    curPipe: null, curBind: null, uv: -1, up: -1, um: -1, dtBound: false, vpOk: false, scOk: false, ib: null, ibf: 0, nvb: 0,
    ref: -1, bf: -1, passW: 0, passH: 0, stencilSurface: null };
  const vbB = new Array(8).fill(null), vbO = new Int32Array(8), vpL = new Float64Array(6), scL = new Int32Array(4), uoffs = new Uint32Array(3);
  const vpRaw = new Uint32Array(6), scRaw = new Uint32Array(4);
  const blendColor = { r: 0, g: 0, b: 0, a: 0 };
  let vbuf = null, ibuf = null, ubuf = null, ubind = null, vcap = 0, icap = 0, ucap = 0;
  let vbufUid = 0, ibufUid = 0, dtBind = null, dtBindUid = 0;

  // Storage Draw-Table: direct draws occupy [0 .. DT_DIRECT_MAX), cached 6..64-draw bundles own fixed 64-slot blocks
  // in [DT_DIRECT_MAX .. DT_MAX_SLOTS) (2,048 blocks = 2.67x capacity, zero Map delete+set on hit, clock eviction).
  const DT_DIRECT_MAX = 16384, DT_CHUNK_MAX = 64, DT_MAX_BLOCKS = 4096;
  const DT_MAX_SLOTS = DT_DIRECT_MAX + DT_MAX_BLOCKS * DT_CHUNK_MAX;   // 278,528 slots x 32 B = 8.5 MiB
  const dtDescBuf = useBundle ? device.createBuffer({ size: DT_MAX_SLOTS * 32, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST }) : null;
  const cpuDtDescs = useBundle ? new Uint32Array(DT_MAX_SLOTS * 8) : null;
  let curUniEndW = 0;
  function writeDtSlot(slot, h, uvB, upB, umB) {
    const o = slot << 3, uv = uvB >>> 4, up = upB >>> 4, um = umB >>> 4;
    const uBase = curUniBase >>> 2, vTab = uBase + (uv << 2), pTab = uBase + (up << 2);
    cpuDtDescs[o] = uv;
    cpuDtDescs[o + 1] = up;
    cpuDtDescs[o + 2] = um;
    cpuDtDescs[o + 3] = vTab < curUniEndW ? h[vTab] : 0;
    if (pTab + 3 < curUniEndW) {
      cpuDtDescs[o + 4] = h[pTab];
      cpuDtDescs[o + 5] = h[pTab + 1];
      cpuDtDescs[o + 6] = h[pTab + 2];
      cpuDtDescs[o + 7] = h[pTab + 3];
    } else {
      cpuDtDescs[o + 4] = pTab < curUniEndW ? h[pTab] : 0;
      cpuDtDescs[o + 5] = pTab + 1 < curUniEndW ? h[pTab + 1] : 0;
      cpuDtDescs[o + 6] = pTab + 2 < curUniEndW ? h[pTab + 2] : 0;
      cpuDtDescs[o + 7] = 0;
    }
  }
  let dtDirectCur = 0, dtDirtyAny = false;
  const dtDirtyBits = useBundle ? new Uint32Array(DT_MAX_BLOCKS >>> 5) : null; // 64 words: dirty 64-slot bundle blocks
  const blockBits = new Uint32Array(DT_MAX_BLOCKS >>> 5);              // 64 words: bit=1 means block in use
  const blockEntry = new Array(DT_MAX_BLOCKS).fill(null);              // blockId -> active bundleCache entry
  let blocksUsed = 0, clockHand = 0;
  const deferredFreeBlocks = [];
  const bundleCache = new Map();       // numeric 53-bit key -> { key, bundle, blockId, slotBase, len, sig, refs, lastEncN }
  const bundleRefs = new Map();        // resource uid -> Set<entry>
  let seenCur = new Map(), seenPrev = new Map(); // 2-generation admission filter (never loses warm 2nd-hit chunks)
  function freeBlockBit(b) { blockBits[b >>> 5] &= ~(1 << (b & 31)); blockEntry[b] = null; blocksUsed--; }
  function allocBlockBit() {
    for (let w = 0; w < blockBits.length; w++) {
      const inv = (~blockBits[w]) >>> 0;
      if (inv) {
        const bit = 31 - Math.clz32(inv & -inv);
        blockBits[w] |= (1 << bit);
        blocksUsed++;
        return (w << 5) | bit;
      }
    }
    return -1;
  }
  const evictedKeys = new Set();       // stats only: chunk keys whose bundle was evicted (ddFsEvicted)
  function evictBundle(entry) {
    if (!bundleCache.delete(entry.key)) return;
    if (evictedKeys.size < 1 << 20) evictedKeys.add(entry.key);
    blockEntry[entry.blockId] = null;
    for (let i = 0; i < entry.refs.length; i++) {
      const s = bundleRefs.get(entry.refs[i]);
      if (s) { s.delete(entry); if (!s.size) bundleRefs.delete(entry.refs[i]); }
    }
    if (entry.lastEncN === ps_.encN) deferredFreeBlocks.push(entry.blockId);
    else freeBlockBit(entry.blockId);
  }
  function evictBundlesFor(uid) {
    if (!useBundle || !uid) return;
    const s = bundleRefs.get(uid);
    if (!s) return;
    for (const entry of [...s]) evictBundle(entry);
  }
  function clearBundles() {
    if (!useBundle) return;
    for (const entry of [...bundleCache.values()]) evictBundle(entry);
    bundleRefs.clear();
  }
  function allocBundleBlock() {
    if (blocksUsed < DT_MAX_BLOCKS) return allocBlockBit();
    // Sample 64 entries from clockHand and evict the oldest not used in the current encoder (O(1), zero Map iteration).
    let best = null, bestEnc = 0x7fffffff;
    for (let k = 0; k < 64; k++) {
      const idx = clockHand++;
      if (clockHand >= DT_MAX_BLOCKS) clockHand = 0;
      const e = blockEntry[idx];
      if (e && e.lastEncN !== ps_.encN && e.lastEncN < bestEnc) { best = e; bestEnc = e.lastEncN; }
    }
    if (!best) {
      for (let i = 0; i < DT_MAX_BLOCKS; i++) {
        const e = blockEntry[i];
        if (e && e.lastEncN !== ps_.encN) { best = e; break; }
      }
    }
    if (!best) return -1;
    cumStats.bundleEvictLru++;
    evictBundle(best);
    return allocBlockBit();
  }
  function flushDtDescs() {
    if (!useBundle) return;
    if (dtDirectCur > 0) {
      cumStats.wbDt += dtDirectCur * 32; cumStats.wbDtCalls++;
      device.queue.writeBuffer(dtDescBuf, 0, cpuDtDescs, 0, dtDirectCur * 8);
      dtDirectCur = 0;
    }
    if (!dtDirtyAny) return;
    // Coalesce dirty 64-slot (2 KB) blocks separated by <=2 clean blocks to skip untouched holes without fragmenting IPC.
    let runStart = -1, runEnd = -1;
    for (let w = 0; w < dtDirtyBits.length; w++) {
      let bits = dtDirtyBits[w];
      if (!bits) continue;
      dtDirtyBits[w] = 0;
      const baseBlock = w << 5;
      while (bits) {
        const lsb = bits & -bits;
        const b = baseBlock + (31 - Math.clz32(lsb));
        bits ^= lsb;
        if (runStart < 0) { runStart = b; runEnd = b + 1; }
        else if (b <= runEnd + 2) { runEnd = b + 1; }
        else {
          const s0 = DT_DIRECT_MAX + runStart * DT_CHUNK_MAX;
          const cnt = (runEnd - runStart) * DT_CHUNK_MAX;
          cumStats.wbDt += cnt * 32; cumStats.wbDtCalls++;
          device.queue.writeBuffer(dtDescBuf, s0 * 32, cpuDtDescs, s0 * 8, cnt * 8);
          runStart = b; runEnd = b + 1;
        }
      }
    }
    if (runStart >= 0) {
      const s0 = DT_DIRECT_MAX + runStart * DT_CHUNK_MAX;
      const cnt = (runEnd - runStart) * DT_CHUNK_MAX;
      cumStats.wbDt += cnt * 32; cumStats.wbDtCalls++;
      device.queue.writeBuffer(dtDescBuf, s0 * 32, cpuDtDescs, s0 * 8, cnt * 8);
    }
    dtDirtyAny = false;
  }
  const enc = () => { const e = ps_.enc || (ps_.enc = device.createCommandEncoder()); return T.on ? tEnc : e; };
  const preEnc = () => ps_.preEnc || (ps_.preEnc = device.createCommandEncoder());
  // ---- one step of the game, two pictures (web/midframe.js) ----
  // Under a cap of 30 the packet of a step is drawn with the constants halfway from the step before, and its encoder calls are kept on a tape.
  // When that picture is on the screen the tape is played with the step's own constants. Until then (T.on, T.due) nothing the tape names may
  // change: the arenas (the next packet plays the tape before its upload), versions of rewritten buffers, freed objects. Query results come
  // from the first picture. The tape holds [code, arguments...]; only the two offsets of the shader constants differ between the pictures.
  const MF = globalThis.MidFrame && opts.mid !== false && presentMode === 'raf' && !useBundle ? new globalThis.MidFrame(id => midOf[id]) : null, midOf = [];     // pipeline id -> the constants its shaders read
  const T = { on: false, due: false, n: 0, t: [], dead: [], uv: 0, up: 0, um: 0, rt: null, q: null, w: 0, h: 0, off: 0, rest: 10000, gms: [] };
  const kill = o => { if (T.on || T.due) T.dead.push(o); else o.destroy(); };
  const tPass = { p: null,
    setPipeline(x) { this.p.setPipeline(x); T.t[T.n++] = 1; T.t[T.n++] = x; },
    setBindGroup(i, g, off, s0, n) {
      const t = T.t;
      if (g === ubind) { this.p.setBindGroup(i, g, off, s0, n); t[T.n++] = 2; t[T.n++] = T.uv; t[T.n++] = T.up; t[T.n++] = T.um; }
      else if (off) { this.p.setBindGroup(i, g, off); t[T.n++] = 3; t[T.n++] = i; t[T.n++] = g; t[T.n++] = off[0]; }
      else { this.p.setBindGroup(i, g); t[T.n++] = 4; t[T.n++] = i; t[T.n++] = g; }
    },
    setVertexBuffer(i, b, o) { this.p.setVertexBuffer(i, b, o); const t = T.t; t[T.n++] = 5; t[T.n++] = i; t[T.n++] = b; t[T.n++] = o; },
    setIndexBuffer(b, f) { this.p.setIndexBuffer(b, f); const t = T.t; t[T.n++] = 6; t[T.n++] = b; t[T.n++] = f; },
    drawIndexed(n, i, f, v, k) { this.p.drawIndexed(n, i, f, v, k); const t = T.t; t[T.n++] = 7; t[T.n++] = n; t[T.n++] = i; t[T.n++] = f; t[T.n++] = v; t[T.n++] = k; },
    draw(n, i = 1, f = 0, k = 0) { this.p.draw(n, i, f, k); const t = T.t; t[T.n++] = 8; t[T.n++] = n; t[T.n++] = i; t[T.n++] = f; t[T.n++] = k; },
    setViewport(x, y, w, h, a, b) { this.p.setViewport(x, y, w, h, a, b); const t = T.t; t[T.n++] = 9; t[T.n++] = x; t[T.n++] = y; t[T.n++] = w; t[T.n++] = h; t[T.n++] = a; t[T.n++] = b; },
    setScissorRect(x, y, w, h) { this.p.setScissorRect(x, y, w, h); const t = T.t; t[T.n++] = 10; t[T.n++] = x; t[T.n++] = y; t[T.n++] = w; t[T.n++] = h; },
    setStencilReference(r) { this.p.setStencilReference(r); T.t[T.n++] = 11; T.t[T.n++] = r; },
    setBlendConstant(c) { this.p.setBlendConstant(c); T.t[T.n++] = 12; T.t[T.n++] = { r: c.r, g: c.g, b: c.b, a: c.a }; },
    beginOcclusionQuery(i) { this.p.beginOcclusionQuery(i); }, endOcclusionQuery() { this.p.endOcclusionQuery(); },
    end() { this.p.end(); T.t[T.n++] = 13; },
  };
  const tEnc = {
    beginRenderPass(d) {
      const c = { colorAttachments: d.colorAttachments.map(x => ({ ...x })) }; if (d.depthStencilAttachment) c.depthStencilAttachment = { ...d.depthStencilAttachment };
      T.t[T.n++] = 14; T.t[T.n++] = c; tPass.p = ps_.enc.beginRenderPass(d); return tPass;
    },
    copyTextureToTexture(a, b, z) { ps_.enc.copyTextureToTexture(a, b, z); T.t[T.n++] = 15; T.t[T.n++] = a; T.t[T.n++] = b; T.t[T.n++] = z; },
    copyBufferToBuffer(...x) { ps_.enc.copyBufferToBuffer(...x); }, copyTextureToBuffer(...x) { ps_.enc.copyTextureToBuffer(...x); },
  };
  function playTape() {
    if (!T.due) return;
    const t = T.t, end = T.n, e = enc(); let p = null;
    for (let i = 0; i < end;) switch (t[i]) {
      case 1: p.setPipeline(t[i + 1]); i += 2; break;
      case 2: uoffs[0] = t[i + 1]; uoffs[1] = t[i + 2]; uoffs[2] = t[i + 3]; p.setBindGroup(0, ubind, uoffs, 0, 3); i += 4; break;
      case 3: p.setBindGroup(t[i + 1], t[i + 2], [t[i + 3]]); i += 4; break;
      case 4: p.setBindGroup(t[i + 1], t[i + 2]); i += 3; break;
      case 5: p.setVertexBuffer(t[i + 1], t[i + 2], t[i + 3]); i += 4; break;
      case 6: p.setIndexBuffer(t[i + 1], t[i + 2]); i += 3; break;
      case 7: p.drawIndexed(t[i + 1], t[i + 2], t[i + 3], t[i + 4], t[i + 5]); i += 6; break;
      case 8: p.draw(t[i + 1], t[i + 2], t[i + 3], t[i + 4]); i += 5; break;
      case 9: p.setViewport(t[i + 1], t[i + 2], t[i + 3], t[i + 4], t[i + 5], t[i + 6]); i += 7; break;
      case 10: p.setScissorRect(t[i + 1], t[i + 2], t[i + 3], t[i + 4]); i += 5; break;
      case 11: p.setStencilReference(t[i + 1]); i += 2; break;
      case 12: p.setBlendConstant(t[i + 1]); i += 2; break;
      case 13: p.end(); i++; break;
      case 14: p = e.beginRenderPass(t[i + 1]); i += 2; break;
      case 15: e.copyTextureToTexture(t[i + 1], t[i + 2], t[i + 3]); i += 4; break;
      default: throw new Error('tape: code ' + t[i]);
    }
    e.copyTextureToTexture({ texture: T.rt }, { texture: T.q.tex }, [T.w, T.h]);
    dropTape();
  }
  // The end of a step drawn twice: what was kept for the tape may change again.
  function dropTape() {
    T.on = T.due = false; T.t.length = 0; T.n = 0; T.rt = T.q = null;
    flushEnc(); for (const o of T.dead) o.destroy(); T.dead.length = 0;
  }
  // Is this step drawn twice? Only under a cap that leaves a refresh free, in play, when the halfway picture can still make its refresh.
  function midStep(h, f32, s, end) {
    if (!MF) return false;
    if (!(step > 1.5 * period) || lost || gov?.noMid) { MF.reset(); return false; }     // no room on the processor: not even the comparing
    const ok = MF.next(h, f32, h[s] >>> 2, end, h[s + 6], h[s + 7]);
    if (!ok || gating || firstFrame || opts.mid === 'pair') return false;
    const n = Math.round(step / period);
    if (!shownQ.length && rafSince >= n - (n >> 1)) { cumStats.midLate = (cumStats.midLate || 0) + 1; return false; }
    return performance.now() >= T.off;
  }
  function endPass() {
    if (!ps_.pass) return;
    ps_.pass.end();
    ps_.pass = null; ps_.rt = null; ps_.ds = null; ps_.rtId = ps_.dsId = -1; ps_.curPipe = null; ps_.curBind = null; ps_.uv = -1; ps_.dtBound = false;
    ps_.stencilSurface = null;
    ps_.vpOk = ps_.scOk = false; ps_.ib = null; ps_.nvb = 0; vbB.fill(null); ps_.ref = -1; ps_.bf = -1;
  }
  function flushEnc() {
    endPass();
    if (!ps_.enc && !ps_.preEnc) return;
    if (blobStageOff > 0) { cumStats.wbBlob += blobStageOff; cumStats.wbBlobFlushes++; qWriteBuf(blobStage, 0, cpuBlobStage, 0, blobStageOff); blobStageOff = 0; }
    if (ps_.enc) resolveQueries();
    flushDtDescs();
    // Split preEnc and enc into separate submits on compat / Qualcomm / Mali Dawn drivers (OUTLAST-RE 5348b37).
    if (splitPreSubmit) {
      if (ps_.preEnc) device.queue.submit([ps_.preEnc.finish()]);
      if (ps_.enc) device.queue.submit([ps_.enc.finish()]);
    } else if (ps_.preEnc && ps_.enc) device.queue.submit([ps_.preEnc.finish(), ps_.enc.finish()]);
    else if (ps_.preEnc) device.queue.submit([ps_.preEnc.finish()]);
    else device.queue.submit([ps_.enc.finish()]);
    while (etcDying.length) etcDying.pop().destroy();
    etcUsed = 0;
    // Ask for the query results of this submit now, not at the end of the packet.
    for (const m of qMaps) m.ready ||= onLoss.wait(m.mb.mapAsync(GPUMapMode.READ).then(() => true, () => false));
    // Retired versions can still be read by both the pre-encoder and recorded draws.
    // Destroy excess buffers only after their command buffers have been submitted.
    const keep = T.on || T.due;                  // the tape still names them
    while (!keep && (pool.length > POOL_MAX_COUNT || poolBytes > POOL_MAX_BYTES)) {
      const ev = pool.shift();
      poolBytes -= ev.size;
      ev.buf.destroy();
      destroyedBuffers++;
    }
    ps_.preEnc = null; ps_.enc = null; if (!keep) { ps_.encN++; ps_.ringN = 0; }
    while (deferredFreeBlocks.length) freeBlockBit(deferredFreeBlocks.pop());
  }
  // D3D9 lets a depth surface be larger than the render target (the game leaves the screen depth bound while drawing
  // 128x128 targets); WebGPU wants equal sizes, so such a pass gets a depth texture of the target's size, per depth
  // surface. Its contents are its own: depth written by a full-size pass is not seen by the smaller one.
  function sizedDepth(ds, w, h) {
    const key = w + 'x' + h;
    let d = (ds.sized ||= new Map()).get(key);
    if (!d) {
      const tex = device.createTexture({ size: [w, h], format: ds.fmt, usage: GPUTextureUsage.RENDER_ATTACHMENT });
      createdTextures++;
      ds.sized.set(key, d = { tex, view: tex.createView(), fresh: true, clear: null, stencilLive: false });
    }
    return d;
  }
  // Verify mathematically that a 2-triangle (6-index/vertex) opaque quad covers 100% of [0..rtW]x[0..rtH] in NDC.
  function isDrawFullCover(h, f32, u8, a, pe, rtW, rtH, vtxBase) {
    // A pending pipeline skips its draw. Keep the color that the quad would have replaced.
    if (!pe?.p || !pe.fullOpaque || (!pe.vsNdc && !pe.vsQuad2d)) return false;
    if (h[a + X_COUNT] !== 6 || h[a + X_NINST] > 1) return false;
    if (h[a + X_VP] !== 0 || h[a + X_VP + 1] !== 0 || h[a + X_VP + 2] < rtW || h[a + X_VP + 3] < rtH) return false;
    if (h[a + X_SC] !== 0 || h[a + X_SC + 1] !== 0 || h[a + X_SC + 2] < rtW || h[a + X_SC + 3] < rtH) return false;
    if (pe.v0Off < 0 || pe.v0Stride < 8 || !pe.order.length) return false;
    const smask = h[a + X_SMASK], s0 = pe.order[0];
    if (!(smask >> s0 & 1)) return false;
    const so = a + X_STREAM + 2 * popc(smask & ((1 << s0) - 1)), vbId = h[so], vbOff = h[so + 1];
    let srcU8, baseOff;
    if (vbId) {
      const b = bufsA[vbId];
      if (!b || !b.head) return false;
      srcU8 = b.head; baseOff = vbOff;
    } else {
      srcU8 = u8; baseOff = vtxBase + vbOff;
    }
    const ifmt = h[a + X_IFMT], first = h[a + X_FIRST], baseV = h[a + X_BASEV] | 0;
    let idxs = null;
    if (ifmt) {
      const ibId = h[a + X_IB], ibOff = h[a + X_IOFF];
      let ibU8, ibBase;
      if (ibId) {
        const b = bufsA[ibId];
        if (!b || !b.head) return false;
        ibU8 = b.head; ibBase = ibOff;
      } else {
        ibU8 = u8; ibBase = curIdxBase + ibOff;
      }
      const dv = new DataView(ibU8.buffer, ibU8.byteOffset, ibU8.byteLength);
      idxs = [0, 0, 0, 0, 0, 0];
      for (let k = 0; k < 6; k++) {
        const p = ibBase + (first + k) * (ifmt === 1 ? 2 : 4);
        if (p + (ifmt === 1 ? 2 : 4) > ibU8.byteLength) return false;
        idxs[k] = (ifmt === 1 ? dv.getUint16(p, true) : dv.getUint32(p, true)) + baseV;
      }
    }
    const dv = new DataView(srcU8.buffer, srcU8.byteOffset, srcU8.byteLength);
    let c56x = 0, c56y = 0, c56w = 0;
    if (pe.vsQuad2d) {
      // Read uc.c[56] (group 3, reg 8) from curUniBase.
      let uOff = h[a + X_UV];
      if (pe.useDt) {
        const tabWord = (curUniBase + uOff) >>> 2;
        const g3 = h[tabWord + 3]; // group 3 vec4f index
        uOff = (g3 + 8) << 4;
      } else {
        uOff += 56 * 16;
      }
      const fw = (curUniBase + uOff) >>> 2;
      c56x = f32[fw]; c56y = f32[fw + 1]; c56w = f32[fw + 3];
    }
    const isFloat = pe.v0Fmt.startsWith('float32');
    const isUbyte = pe.v0Fmt === 'uint8x4' || pe.v0Fmt === 'unorm8x4';
    if (!isFloat && !(pe.vsQuad2d && isUbyte)) return false;
    let minX = 1e9, maxX = -1e9, minY = 1e9, maxY = -1e9;
    let corners = 0;
    for (let k = 0; k < 6; k++) {
      const vi = idxs ? idxs[k] : (first + k);
      const p = baseOff + vi * pe.v0Stride + pe.v0Off;
      if (p < 0 || p + (isFloat ? 8 : 4) > srcU8.byteLength) return false;
      let nx, ny;
      if (pe.vsNdc) {
        nx = dv.getFloat32(p, true); ny = dv.getFloat32(p + 4, true);
      } else {
        let v0, v1, v2 = 0, v3 = 0;
        if (isFloat) {
          v0 = dv.getFloat32(p, true); v1 = dv.getFloat32(p + 4, true);
          if (pe.v0Fmt === 'float32x4' && p + 16 <= srcU8.byteLength) { v2 = dv.getFloat32(p + 8, true); v3 = dv.getFloat32(p + 12, true); }
        } else {
          const mul = pe.v0Fmt === 'unorm8x4' ? 1 / 255 : 1;
          v0 = srcU8[p] * mul; v1 = srcU8[p + 1] * mul; v2 = srcU8[p + 2] * mul; v3 = srcU8[p + 3] * mul;
        }
        const rx = (v0 + 256 * v1) * c56w + c56x;
        const ry = (v2 + 256 * v3) * c56w + c56y;
        nx = 2 * rx - 1;
        ny = 2 * (1 - ry) - 1;
      }
      if (nx < minX) minX = nx; if (nx > maxX) maxX = nx;
      if (ny < minY) minY = ny; if (ny > maxY) maxY = ny;
      if (nx <= -0.999 && ny <= -0.999) corners |= 1;
      if (nx >= 0.999 && ny <= -0.999) corners |= 2;
      if (nx <= -0.999 && ny >= 0.999) corners |= 4;
      if (nx >= 0.999 && ny >= 0.999) corners |= 8;
    }
    return corners === 15 && minX <= -0.999 && maxX >= 0.999 && minY <= -0.999 && maxY >= 0.999;
  }
  // Packet-level exact attachment liveness, phantom-DS stripping, full-cover clear promotion, dead-pass elision, and zero-copy blit swap.
  const pktDiscards = new Map();
  const pktDropDs = new Set();
  const pktDeadDraws = new Set();
  const pktClearLoad = new Set();
  const pktNoSten = new Set();     // passes (by their first draw) without stencil draws or clears
  const pktSwapBlits = new Set();
  const evType = new Uint8Array(4096), evFlags = new Uint8Array(4096);
  const evA = new Int32Array(4096), evB = new Int32Array(4096), evC = new Int32Array(4096), evD = new Int32Array(4096);
  const evDsKey = new Array(4096);
  const evDrawsStart = new Int32Array(4096), evDrawsEnd = new Int32Array(4096), evDrawOffs = new Int32Array(16384);
  const evSampStart = new Int32Array(4096), evSampEnd = new Int32Array(4096);
  const evSampBuf = new Int32Array(16384);
  const liveColor = new Map(), liveDepth = new Map(), liveSten = new Map();
  let curVtxBase = 0, curIdxBase = 0;
  function dsKeyOf(dsId, rt, rtl) {
    if (!dsId) return 0;
    const ds = resA[dsId];
    if (ds && rt && rt.tex) {
      const rw = typeof lvlW === 'function' ? lvlW(rt, rtl) : rt.w;
      const rh = typeof lvlH === 'function' ? lvlH(rt, rtl) : rt.h;
      if (rw !== ds.w || rh !== ds.h) return dsId + ':' + rw + 'x' + rh;
    }
    return dsId;
  }
  function computePacketDiscards(h, start, end) {
    const f32 = typeof M !== 'undefined' ? M.HEAPF32 : null;
    const u8 = typeof M !== 'undefined' ? M.HEAPU8 : null;
    const hasNoDs = typeof getNoDsPipe === 'function';
    const hasFc = typeof isDrawFullCover === 'function' && f32 && u8;
    pktDiscards.clear();
    pktDropDs.clear();
    pktDeadDraws.clear();
    pktClearLoad.clear(); pktNoSten.clear();
    pktSwapBlits.clear();
    // Phase 0: identify contiguous render passes on (rtId, dsId, rtl, srgb) where NO draw uses DS and NO query runs (phantom DS!).
    let qDepth = 0;
    {
      let grpStart = -1, grpRt = -1, grpDs = -1, grpRtl = 0, grpSrgb = 0, grpDropOk = false;
      const grpOffs = [], touchedPipes = new Set();
      const flushGrp = () => {
        if (grpDropOk && grpOffs.length) {
          for (let k = 0; k < grpOffs.length; k++) pktDropDs.add(grpOffs[k]);
        }
        grpOffs.length = 0; grpStart = -1; grpDropOk = false;
      };
      for (let i = start; i < end;) {
        const op = h[i] & 255, a = i + 1;
        i = a + (h[i] >>> 8);
        if (op === GPU_PIPE || op === GPU_UNPIPE) {
          touchedPipes.add(h[a]);
        } else if (op === GPU_QUERY) {
          if (h[a + 2] === 1) qDepth++; else if (h[a + 2] === 2 && qDepth > 0) qDepth--;
          grpDropOk = false; // queries share the open render pass: never split a queried pass by dropping DS between queries!
        } else if (op === GPU_DRAW) {
          const rtId = h[a + X_RT], dsId = h[a + X_DS], rtl = h[a + X_RTL], srgb = h[a + X_SRGB];
          const pid = h[a + X_PIPE], pe = touchedPipes.has(pid) ? null : pipeArr[pid];
          if (grpStart < 0 || rtId !== grpRt || dsId !== grpDs || rtl !== grpRtl || srgb !== grpSrgb) {
            flushGrp();
            grpStart = a; grpRt = rtId; grpDs = dsId; grpRtl = rtl; grpSrgb = srgb;
            grpDropOk = !!(rtId && dsId && qDepth === 0);
          }
          if (grpDropOk) {
            if (!hasNoDs || !pe || !pe.p || pe.usesDs || !getNoDsPipe(pe)) grpDropOk = false;
            else grpOffs.push(a);
          }
        } else if (op === GPU_CLEAR || op === GPU_BLIT || op === GPU_PRESENT || op === GPU_READ || op === GPU_FREE ||
                   op === GPU_TEXDATA) {
          flushGrp();
        }
      }
      flushGrp();
    }
    // Phase 1: build pass/event stream with effective dsId (after phantom-DS stripping, adjacent same-RT passes coalesce!).
    let ne = 0, ns = 0, nd = 0, curPass = -1, pRt = -1, pRtl = 0, pDs = -1, pSrgb = 0, openRt = 0, openRtl = 0, openDs = 0;
    qDepth = 0;
    const newBinds = new Map(), touchedPipes1 = new Set();
    for (let i = start; i < end && ne < 4094;) {
      const op = h[i] & 255, a = i + 1;
      i = a + (h[i] >>> 8);
      if (op === GPU_PIPE || op === GPU_UNPIPE) {
        touchedPipes1.add(h[a]);
      } else if (op === GPU_DRAW) {
        const rtId = h[a + X_RT], dropDs = pktDropDs.has(a), dsId = dropDs ? 0 : h[a + X_DS], rtl = h[a + X_RTL], srgb = h[a + X_SRGB];
        const pid = h[a + X_PIPE], pe = touchedPipes1.has(pid) ? null : pipeArr[pid];
        const rt = rtId ? resA[rtId] : null;
        if (curPass < 0 || rtId !== pRt || dsId !== pDs || rtl !== pRtl || srgb !== pSrgb) {
          curPass = ne++;
          evType[curPass] = 1; // pass
          evA[curPass] = a; evB[curPass] = rtId; evC[curPass] = dsId; evD[curPass] = rtl;
          evDsKey[curPass] = dsKeyOf(dsId, rt, rtl);
          // evFlags bits: 1=usesSten, 2=tainted(must store), 4=writesColor, 8=hasQuery, 16=fullCoverFirstDraw
          let fl = 0;
          if (!pe || pe.sten) fl |= 1;
          if (!pe || (pe.cwrite & 15) !== 0) fl |= 4;
          if (qDepth > 0) fl |= 8;
          if (hasFc && rt && rt.tex && rtl === 0 && isDrawFullCover(h, f32, u8, a, pe, rt.w, rt.h, curVtxBase)) fl |= 16;
          evFlags[curPass] = fl;
          evSampStart[curPass] = ns; evSampEnd[curPass] = ns;
          evDrawsStart[curPass] = nd; evDrawsEnd[curPass] = nd;
          pRt = openRt = rtId; pDs = openDs = dsId; pRtl = openRtl = rtl; pSrgb = srgb;
        } else {
          if (!pe || pe.sten) evFlags[curPass] |= 1;
          if (!pe || (pe.cwrite & 15) !== 0) evFlags[curPass] |= 4;
          if (qDepth > 0) evFlags[curPass] |= 8;
        }
        if (nd < 16384) { evDrawOffs[nd++] = a; evDrawsEnd[curPass] = nd; }
        const bid = (pe && pe.emptyBinds) ? 0 : h[a + X_BINDS];
        if (bid) {
          const be = newBinds.size && newBinds.has(bid) ? newBinds.get(bid) : bindArr[bid];
          if (be) {
            const rtTids = be.rtTids;
            if (rtTids) {
              for (let k = 0; k < rtTids.length && ns < 16384; k++) evSampBuf[ns++] = rtTids[k];
              evSampEnd[curPass] = ns;
            }
          } else {
            evFlags[curPass] |= 2; // unknown bind: conservatively mark tainted
          }
        }
      } else if (op === GPU_CLEAR) {
        const rtId = h[a], dsId = h[a + 1], flags = h[a + 2], lvl = h[a + 10];
        const x0 = h[a + 6], y0 = h[a + 7], x1 = h[a + 8], y1 = h[a + 9];
        const rt = rtId ? resA[rtId] : null, ds = dsId ? resA[dsId] : null;
        const doC = !!((flags & 1) && rt && rt.tex);
        const rw = doC ? (typeof lvlW === 'function' ? lvlW(rt, lvl) : rt.w) : 0;
        const rh = doC ? (typeof lvlH === 'function' ? lvlH(rt, lvl) : rt.h) : 0;
        const effW = doC ? rw : (ds ? ds.w : 0), effH = doC ? rh : (ds ? ds.h : 0);
        const fullC = doC && lvl === 0 && x0 === 0 && y0 === 0 && x1 >= rt.w && y1 >= rt.h;
        const fullD = (flags & 6) && ds && x0 === 0 && y0 === 0 && x1 >= effW && y1 >= effH;
        // clear() draws a clear of what the open pass draws to inside that pass. The pass then holds the cleared values the next one loads,
        // so its attachments are not dead. They were dropped, and an iPhone read old stencil: the shadow under a car also fell on its trunk (2026-12-29).
        const inPass = (doC && rtId === openRt && lvl === openRtl) || ((flags & 6) && dsId && dsId === openDs);
        if (inPass) {
          if (curPass >= 0) evFlags[curPass] |= (flags & 4) && dsId && dsId === openDs ? 3 : 2;
        } else if (fullC || fullD) {
          const e = ne++;
          evType[e] = 2; // full clear
          evA[e] = fullC ? rtId : 0; evB[e] = fullD ? dsId : 0;
          evDsKey[e] = fullD ? dsKeyOf(dsId, doC ? rt : null, lvl) : 0;
          evFlags[e] = (fullC ? 1 : 0) | (fullD && (flags & 2) ? 2 : 0) | (fullD && (flags & 4) ? 4 : 0);
        } else if (curPass >= 0) {
          evFlags[curPass] |= 2;
        }
        curPass = -1;
      } else if (op === GPU_BLIT) {
        const sId = h[a], dId = h[a + 6], sl = h[a + 1], dl = h[a + 7];
        const sx0 = h[a + 2], sy0 = h[a + 3], sx1 = h[a + 4], sy1 = h[a + 5];
        const dx0 = h[a + 8], dy0 = h[a + 9], dx1 = h[a + 10], dy1 = h[a + 11];
        const s = resA[sId], d = resA[dId];
        const fullD = d && d.tex && dl === 0 && dx0 === 0 && dy0 === 0 && dx1 >= d.w && dy1 >= d.h;
        const canSwap = !!(fullD && s && d && s !== d && s.tex && d.tex && !s.depth && !d.depth && !s.bc && !d.bc &&
          s.target && d.target && s.dim === '2d' && d.dim === '2d' &&
          s.layers === 1 && d.layers === 1 && s.levels === 1 && d.levels === 1 && sl === 0 && dl === 0 &&
          s.fmt === d.fmt && s.w === d.w && s.h === d.h && sx0 === 0 && sy0 === 0 && sx1 === s.w && sy1 === s.h);
        const e = ne++;
        evType[e] = 3; // blit
        evA[e] = sId; evB[e] = fullD ? dId : 0; evC[e] = a;
        evFlags[e] = ((d && d.depth) ? 2 : 1) | (canSwap ? 8 : 0);
        curPass = -1;                      // openRt/openDs stay: blit() skips a repeated copy without ending the pass
      } else if (op === GPU_PRESENT || op === GPU_READ) {
        const e = ne++;
        evType[e] = 4; // read/present
        evA[e] = h[a];
        curPass = -1; openRt = openDs = 0;
      } else if (op === GPU_FREE) {
        const e = ne++;
        evType[e] = 5; // free
        evA[e] = h[a];
        curPass = -1;
      } else if (op === GPU_BINDS) {
        const bid = h[a], mask = h[a + 1], base = a + 6 - D_TEX, rtTids = [];
        for (let s = 0; s < GPU_STAGES; s++) if (mask >> s & 1) {
          const tid = h[base + D_TEX + D_TEXN * s + T_ID];
          if (tid) { const img = resA[tid]; if (!img || img.target || img.depth) rtTids.push(tid); }
        }
        newBinds.set(bid, { rtTids: rtTids.length ? rtTids : null });
      } else if (op === GPU_UNBINDS) {
        newBinds.set(h[a], null);
      } else if (op === GPU_BUFDATA) {
        if (curPass >= 0 && !(h[a + 4] & 0x3000)) evFlags[curPass] |= 2;
      } else if (op === GPU_TEXDATA) {
        if (curPass >= 0) evFlags[curPass] |= 2;
      } else if (op === GPU_QUERY) {
        if (h[a + 2] === 1) qDepth++; else if (h[a + 2] === 2 && qDepth > 0) qDepth--;
        if (curPass >= 0) evFlags[curPass] |= 2 | 8;
      }
    }
    if (!ne) return;
    liveColor.clear(); liveDepth.clear(); liveSten.clear();
    for (let e = ne - 1; e >= 0; e--) {
      const t = evType[e];
      if (t === 5) { // free
        const id = evA[e];
        liveColor.set(id, 0); liveDepth.set(id, 0); liveSten.set(id, 0);
      } else if (t === 4) { // present / read
        liveColor.set(evA[e], 1);
      } else if (t === 3) { // blit
        const sId = evA[e], dId = evB[e], f = evFlags[e];
        // Zero-copy swap when sId's old contents are dead after this blit!
        if ((f & 8) && liveColor.get(sId) === 0) {
          pktSwapBlits.add(evC[e]);
        }
        if (dId) { if (f & 2) liveDepth.set(dId, 0); else liveColor.set(dId, 0); }
        if (f & 2) liveDepth.set(sId, 1); else liveColor.set(sId, 1);
      } else if (t === 2) { // full clear
        const f = evFlags[e], dsk = evDsKey[e];
        if (f & 1) liveColor.set(evA[e], 0);
        if ((f & 2) && dsk) liveDepth.set(dsk, 0);
        if ((f & 4) && dsk) liveSten.set(dsk, 0);
      } else if (t === 1) { // render pass
        const rtId = evB[e], dsId = evC[e], rtl = evD[e], f = evFlags[e], dsk = evDsKey[e];
        if (!(f & 1)) pktNoSten.add(evA[e]);
        // Dead pass elision: no color writes, no stencil, no query, not tainted, and depth is dead after this pass!
        if (!(f & (1 | 2 | 4 | 8)) && (!dsk || liveDepth.get(dsk) === 0)) {
          for (let k = evDrawsStart[e]; k < evDrawsEnd[e]; k++) pktDeadDraws.add(evDrawOffs[k]);
          continue;
        }
        if (!(f & 2)) {
          let dm = 0;
          if (rtId && rtl === 0 && liveColor.get(rtId) === 0) dm |= 1;
          if (dsk && liveDepth.get(dsk) === 0) dm |= 2;
          if (dsk && liveSten.get(dsk) === 0) dm |= 4;
          if (dm) pktDiscards.set(evA[e], dm);
        }
        // Full-cover opaque first draw overwrites entire rt (so previous rt contents are dead before this pass -> loadOp:'clear'!).
        const fullCov = !!(f & 16);
        if (fullCov && rtId) {
          let selfSamp = false;
          for (let k = evSampStart[e]; k < evSampEnd[e]; k++) if (evSampBuf[k] === rtId) { selfSamp = true; break; }
          if (!selfSamp) {
            pktClearLoad.add(evA[e]);
            liveColor.set(rtId, 0);
          } else {
            liveColor.set(rtId, 1);
          }
        } else if (rtId) {
          liveColor.set(rtId, 1);
        }
        if (dsk) { liveDepth.set(dsk, 1); if (f & 1) liveSten.set(dsk, 1); }
        for (let k = evSampStart[e]; k < evSampEnd[e]; k++) {
          const sid = evSampBuf[k];
          liveColor.set(sid, 1); liveDepth.set(sid, 1);
        }
      }
    }
  }
  // Reusable render-pass descriptor objects (zero per-pass JS object allocations across 53 passes/frame).
  const _cAtt = { view: null, loadOp: 'load', clearValue: undefined, storeOp: 'store' };
  const _cArr1 = [_cAtt], _cArr0 = [];
  const _dAtt = { view: null, depthLoadOp: 'load', depthClearValue: 1, depthStoreOp: 'store', stencilLoadOp: 'load', stencilClearValue: 0, stencilStoreOp: 'store' };
  const _pDescC = { colorAttachments: _cArr1 };
  const _pDescD = { colorAttachments: _cArr0, depthStencilAttachment: _dAtt };
  const _pDescCD = { colorAttachments: _cArr1, depthStencilAttachment: _dAtt };
  let suppressPassDiscard = false;
  function openPass(rt, rtl, ds, srgb, cmdOff) {
    endPass();
    const hasC = !!(rt && rt.tex);
    const cKey = hasC ? rtl : 0;
    const c = hasC && rt.clear.size ? rt.clear.get(cKey) : undefined;
    const own = ds && hasC && (lvlW(rt, rtl) !== ds.w || lvlH(rt, rtl) !== ds.h) ? sizedDepth(ds, lvlW(rt, rtl), lvlH(rt, rtl)) : null;
    ps_.stencilSurface = own || ds;
    const z = own ? own.clear : (ds && ds.clear.size ? ds.clear.get(0) : undefined);
    const dm = (!suppressPassDiscard && cmdOff !== undefined && pktDiscards.size) ? (pktDiscards.get(cmdOff) || 0) : 0;
    const fullCovClear = !c && cmdOff !== undefined && pktClearLoad.has(cmdOff);
    if (hasC) {
      _cAtt.view = targetView(rt, rtl, srgb);
      _cAtt.loadOp = (c || fullCovClear) ? 'clear' : 'load';
      _cAtt.clearValue = c || { r: 0, g: 0, b: 0, a: 1 };
      const dC = (dm & 1) !== 0 && rtl === 0 && !(rnGfxPerf && rt && rt.id === RN_SSAO_TMP);
      _cAtt.storeOp = dC ? 'discard' : 'store';
      if (dC) cumStats.discardColor++;
    }
    if (ds) {
      const stObj = ps_.stencilSurface;
      _dAtt.view = own ? own.view : targetView(ds, 0, 0);
      _dAtt.depthLoadOp = own?.fresh || (z && z.z !== undefined) ? 'clear' : 'load';
      _dAtt.depthClearValue = z?.z ?? 1;
      const dD = (dm & 2) !== 0;
      _dAtt.depthStoreOp = dD ? 'discard' : 'store';
      const hasStenClear = !!(z && z.s !== undefined);
      const sDead = !stObj.stencilLive && !hasStenClear;
      _dAtt.stencilLoadOp = own?.fresh || hasStenClear || sDead ? 'clear' : 'load';
      _dAtt.stencilClearValue = z?.s ?? 0;
      // Stencil draws and in-pass clears can both write values the next pass reads.
      const dS = (sDead && pktNoSten.has(cmdOff)) || (dm & 4) !== 0;
      _dAtt.stencilStoreOp = dS ? 'discard' : 'store';
      if (dS) stObj.stencilLive = false;
      else if (hasStenClear) stObj.stencilLive = true;
      if (dD) cumStats.discardDepth++;
      if (dS) cumStats.discardStencil++;
    }
    if (own) { own.fresh = false; own.clear = null; }
    const desc = hasC ? (ds ? _pDescCD : _pDescC) : _pDescD;
    if (qset) desc.occlusionQuerySet = qset;     // on every pass: a query that starts mid-pass must not split it
    ps_.pass = enc().beginRenderPass(desc);
    if (hasC && c) rt.clear.delete(cKey);
    if (ds && !own && z) ds.clear.delete(0);      // a clear pending for the full surface stays pending for it
    if (rt) { rt.used = ps_.encN; rt.gen++; }
    if (ds) { ds.used = ps_.encN; ds.gen++; }
    // Steady = this target was also drawn in the previous frame, so a draw skipped now is redrawn next frame. A target
    // drawn only now and then (one-shot cubemaps, shadow or reflection captures) keeps a skipped draw's hole.
    const tgt = rt || ds;
    if (tgt.lastFrame !== frameNo) { tgt.steady = tgt.lastFrame === frameNo - 1; tgt.lastFrame = frameNo; }
    ps_.steady = tgt.steady;
    ps_.rt = rt; ps_.rtl = rtl; ps_.ds = ds; ps_.srgb = srgb; ps_.draws = 0;
    ps_.passW = hasC ? lvlW(rt, rtl) : ds.w;
    ps_.passH = hasC ? lvlH(rt, rtl) : ds.h;
    pk.passes++;
  }
  // Pending load-op clears of an image run now (it is about to be read, copied or drawn into otherwise).
  function settle(img) {
    if (!img || !img.clear.size) return;
    for (const lvl of [...img.clear.keys()]) img.depth ? openPass(null, 0, img, 0) : openPass(img, lvl, null, 0);
    endPass();
  }
  const argb = v => ({ r: (v >>> 16 & 255) / 255, g: (v >>> 8 & 255) / 255, b: (v & 255) / 255, a: (v >>> 24) / 255 });
  const ringData = new Float32Array(8);
  function ringSlot5(v0, v1, v2, v3, v4) {
    if (ps_.ringN === RING) { flushEnc(); if (ps_.ringN) { ps_.ringN = 0; note('tapering', 'more clears and copies in one step than the ring holds'); } }
    ringData[0] = v0; ringData[1] = v1; ringData[2] = v2; ringData[3] = v3; ringData[4] = v4; ringData[5] = 0; ringData[6] = 0; ringData[7] = 0;
    const off = 256 * ps_.ringN++;
    device.queue.writeBuffer(ring, off, ringData);
    return off;
  }
  function clear(h, f32, a) {
    const rt = h[a] ? res.get(h[a]) : null, ds = h[a + 1] ? res.get(h[a + 1]) : null, flags = h[a + 2], lvl = h[a + 10];
    const x0 = h[a + 6], y0 = h[a + 7], x1 = h[a + 8], y1 = h[a + 9];
    pk.clears++;
    const doC = !!((flags & 1) && rt && rt.tex), doZ = !!((flags & 2) && ds), doS = !!((flags & 4) && ds);
    if (!doC && !doZ && !doS) return;
    if (doC) rt.gen++;
    if (doZ || doS) ds.gen++;
    const color = argb(h[a + 3]);
    const effW = doC ? lvlW(rt, lvl) : (ds ? ds.w : 0), effH = doC ? lvlH(rt, lvl) : (ds ? ds.h : 0);
    const fullC = !doC || (x0 === 0 && y0 === 0 && x1 >= lvlW(rt, lvl) && y1 >= lvlH(rt, lvl));
    const fullD = !(doZ || doS) || (x0 === 0 && y0 === 0 && x1 >= effW && y1 >= effH);
    const touches = ps_.pass && ((doC && ps_.rt === rt && ps_.rtl === lvl) || ((doZ || doS) && ps_.ds === ds));
    const faceSwitch = ps_.pass && doC && (ps_.rt !== rt || ps_.rtl !== lvl);
    if (fullC && fullD && (!touches || ps_.draws === 0 || faceSwitch)) {
      // A whole-image clear (or switching to a new target/cubemap face): close any open pass and defer to the next pass's loadOp.
      if (touches || faceSwitch) endPass();
      clearEpoch++;
      if (doC) rt.clear.set(lvl, color);
      if (doZ || doS) {
        if (doC && (effW !== ds.w || effH !== ds.h)) {
          const own = sizedDepth(ds, effW, effH);
          const z = own.clear || {};
          if (doZ) z.z = f32[a + 4];
          if (doS) { z.s = h[a + 5] & 255; own.stencilLive = true; }
          own.clear = z; own.fresh = false;
        } else {
          const z = ds.clear.get(0) || {};
          if (doZ) z.z = f32[a + 4];
          if (doS) { z.s = h[a + 5] & 255; ds.stencilLive = true; }
          ds.clear.set(0, z);
        }
      }
      return;
    }
    // Otherwise a scissored triangle in a pass with these attachments (the current one when it has them).
    let pr = doC ? rt : null, pl = doC ? lvl : 0, pd = doZ || doS ? ds : null;
    if (ps_.pass && (!pr || (ps_.rt === pr && ps_.rtl === pl)) && (!pd || ps_.ds === pd)) { pr = ps_.rt; pl = ps_.rtl; pd = ps_.ds; }
    else openPass(pr, pl, pd, 0);
    const off = ringSlot5(color.r, color.g, color.b, color.a, f32[a + 4]);
    const pass = ps_.pass, hasC = pr && pr.tex;
    const W = hasC ? lvlW(pr, pl) : pd.w, H = hasC ? lvlH(pr, pl) : pd.h;
    pass.setPipeline(clearPipe(hasC ? targetFmt(pr, ps_.srgb) : null, pd ? pd.fmt : null, (doC ? 1 : 0) | (doZ ? 2 : 0) | (doS ? 4 : 0)));
    ps_.curPipe = null; ps_.uv = -1; ps_.dtBound = false;
    pass.setBindGroup(0, ringBind, [off]);
    if (doS) {
      pass.setStencilReference(h[a + 5] & 255);
      ps_.ref = -1;
      ps_.stencilSurface.stencilLive = true;
    }
    pass.setViewport(0, 0, W, H, 0, 1); ps_.vpOk = false;
    const sx0 = Math.min(x0, W), sy0 = Math.min(y0, H);
    pass.setScissorRect(sx0, sy0, Math.max(0, Math.min(x1, W) - sx0), Math.max(0, Math.min(y1, H) - sy0)); ps_.scOk = false;
    pass.draw(3);
    ps_.draws++;
  }
  const targetFmt = (img, srgb) => srgb && SRGB[img.fmt] ? SRGB[img.fmt] : img.fmt;

  // ---- draws (Storage Draw-Table + Content-Defined-Chunked Cached GPURenderBundle) ---------------------------
  let emptyBind = null;
  // A draw whose bind group does not fit its pipeline is left out. WebGPU would refuse the whole command buffer, or keep a
  // render bundle that fails every frame after: on main1224s 8 of 97 players who got a picture logged it, one for 40 minutes
  // (522,258 errors). The cause we know (a deferred compile taken by a recycled pipeline id) is fixed in makePipe; this says
  // so if another is left, with the two sets of stage kinds (rum gpu.misfit).
  function misfit(pe, be) {
    cumStats.misfit = (cumStats.misfit || 0) + 1;
    pk.skipped++;
    const kind = l => [...texBgls].find(e => e[1] === l)?.[0] ?? '?';
    if (cumStats.misfit <= 3) report(`gpu.js: draw left out, its textures [${kind(be.bgl)}] do not fit its pipeline [${kind(pe.bgl)}]`);
    globalThis.rnRumMisfit?.(`bind ${kind(be.bgl)} pipe ${kind(pe.bgl)}`);
  }
  const getEmptyBind = () => emptyBind || (emptyBind = { bg: device.createBindGroup({ layout: texBgl(NOTEX), entries: [] }), bgl: texBgl(NOTEX), layoutK: NOTEX,
    imgs: [], tids: null, rtTids: null, mark: -1, uid: nextUid++, evicted: false, stageMask: 0, stageWords: null, subTid: 0, subView: null, byBgl: null, ringVariants: null });
  function applyVpSc(pass, h, f32, a) {
    const vp0 = h[a + X_VP], vp1 = h[a + X_VP + 1], vp2 = h[a + X_VP + 2], vp3 = h[a + X_VP + 3], vp4 = h[a + X_VP + 4], vp5 = h[a + X_VP + 5];
    if (!ps_.vpOk || vp0 !== vpRaw[0] || vp1 !== vpRaw[1] || vp2 !== vpRaw[2] || vp3 !== vpRaw[3] || vp4 !== vpRaw[4] || vp5 !== vpRaw[5]) {
      const W = ps_.passW, H = ps_.passH;
      const vx = vp0 < W - 1 ? vp0 : W - 1, vy = vp1 < H - 1 ? vp1 : H - 1;
      const vw = Math.max(1, Math.min(vp2, W - vx)), vh = Math.max(1, Math.min(vp3, H - vy));
      const zmin = Math.min(Math.max(f32[a + X_VP + 4], 0), 1), zmax = Math.max(zmin, Math.min(Math.max(f32[a + X_VP + 5], 0), 1));
      if (!ps_.vpOk || vpL[0] !== vx || vpL[1] !== vy || vpL[2] !== vw || vpL[3] !== vh || vpL[4] !== zmin || vpL[5] !== zmax) {
        pass.setViewport(vx, vy, vw, vh, zmin, zmax);
        vpL[0] = vx; vpL[1] = vy; vpL[2] = vw; vpL[3] = vh; vpL[4] = zmin; vpL[5] = zmax;
      }
      vpRaw[0] = vp0; vpRaw[1] = vp1; vpRaw[2] = vp2; vpRaw[3] = vp3; vpRaw[4] = vp4; vpRaw[5] = vp5; ps_.vpOk = true;
    }
    const sc0 = h[a + X_SC], sc1 = h[a + X_SC + 1], sc2 = h[a + X_SC + 2], sc3 = h[a + X_SC + 3];
    if (!ps_.scOk || sc0 !== scRaw[0] || sc1 !== scRaw[1] || sc2 !== scRaw[2] || sc3 !== scRaw[3]) {
      const W = ps_.passW, H = ps_.passH;
      const sx0 = sc0 < W ? sc0 : W, sy0 = sc1 < H ? sc1 : H;
      const sx1 = Math.min(sc2 > sx0 ? sc2 : sx0, W), sy1 = Math.min(sc3 > sy0 ? sc3 : sy0, H);
      if (!ps_.scOk || scL[0] !== sx0 || scL[1] !== sy0 || scL[2] !== sx1 || scL[3] !== sy1) {
        pass.setScissorRect(sx0, sy0, sx1 - sx0, sy1 - sy0);
        scL[0] = sx0; scL[1] = sy0; scL[2] = sx1; scL[3] = sy1;
      }
      scRaw[0] = sc0; scRaw[1] = sc1; scRaw[2] = sc2; scRaw[3] = sc3; ps_.scOk = true;
    }
  }
  function draw(h, f32, a) {
    if (pktDeadDraws.has(a)) return;
    const pe = pipeArr[h[a + X_PIPE]];
    if (pe && pe.scn !== scNo) scDrawn(pe);
    if (!pe || !pe.p) { pk.skipped++; cumStats.skipped++; if (pe && pe.late) { pk.lateSkip++; cumStats.lateSkip = (cumStats.lateSkip || 0) + 1; if (!ps_.steady) cumStats.lateSkipRare = (cumStats.lateSkipRare || 0) + 1; } if (!pe) note('nopipe', 'a draw names a pipeline id the renderer does not have'); return; }
    if (pe.uDiscard && semEvalUniformDiscard(pe.uDiscard, h, f32, curUniBase, h[a + X_UP], pe.useDt)) return;
    let n = h[a + X_COUNT];
    let ninst = Math.max(1, h[a + X_NINST]);
    if (pe.useDt && dtDirectCur + ninst > DT_DIRECT_MAX) flushEnc();
    // the bind group, and the images it samples: pending clears land first, writes after this encoder wait for it
    const bid = pe.emptyBinds ? 0 : h[a + X_BINDS];
    let be = null;
    if (bid) {
      be = bindArr[bid];
      if (!be) { pk.skipped++; note('nobind', 'a draw names a bind group id the renderer does not have'); return; }
      if (be.evicted) rebuildBind(be);
      const mark = ps_.encN * 65536 + (clearEpoch & 65535);
      if (be.mark !== mark) {
        for (const img of be.imgs) { if (img.clear.size) settle(img); img.used = ps_.encN; img.lastFrame = frameNo; }
        be.mark = ps_.encN * 65536 + (clearEpoch & 65535);
      }
    }
    be = bindForPipe(be || getEmptyBind(), pe);
    if (pe.bgl && be.bgl !== pe.bgl) { misfit(pe, be); return; }
    const noDsP = pktDropDs.has(a) ? getNoDsPipe(pe) : null;
    const dropDs = !!noDsP;
    const rtId = h[a + X_RT], dsId = dropDs ? 0 : h[a + X_DS], rtl = h[a + X_RTL], srgb = h[a + X_SRGB];
    const q = qOpen.length ? qOpen[qOpen.length - 1] : null;
    if (!ps_.pass || rtId !== ps_.rtId || dsId !== ps_.dsId || rtl !== ps_.rtl || srgb !== ps_.srgb) {
      const rt = rtId ? resA[rtId] : null, ds = dsId ? resA[dsId] : null;
      if (!rt && !ds) { pk.skipped++; return; }
      openPass(rt, rtl, ds, srgb, a);
      ps_.rtId = rtId; ps_.dsId = dsId;
    }
    if (pe.sten && ps_.stencilSurface) ps_.stencilSurface.stencilLive = true;
    // vertex and index buffers, before anything is set (a missing one skips the draw)
    const order = pe.order, smask = h[a + X_SMASK];
    if (pe.s1 >= 0 && smask === pe.s1mask) {
      const id = h[a + X_STREAM];
      let buf = vbuf;
      if (id) { const b = bufsA[id]; if (!b) { pk.skipped++; return; } b.used = ps_.encN; buf = b.buf; }
      vbT[0] = buf; vbTo[0] = h[a + X_STREAM + 1];
    } else {
      for (let i = 0; i < order.length; i++) {
        const s = order[i], j = a + X_STREAM + 2 * popc(smask & ((1 << s) - 1)), id = h[j];
        let buf = vbuf;
        if (id) { const b = bufsA[id]; if (!b) { pk.skipped++; return; } b.used = ps_.encN; buf = b.buf; }
        vbT[i] = buf; vbTo[i] = h[j + 1];
      }
    }
    const ifmt = h[a + X_IFMT];
    let ib = null;
    if (ifmt) {
      const id = h[a + X_IB];
      if (id) { const b = bufsA[id]; if (!b) { pk.skipped++; return; } b.used = ps_.encN; ib = b.buf; }
      else ib = ibuf;
    }
    // D3D9 lets a draw read past the end of its index or vertex buffer (zeros, i.e. degenerate triangles). WebGPU refuses it and
    // drops the whole command buffer: one such draw in 882 blanked the screen. Draw the part that exists.
    let room = n;
    if (ifmt) {
      const w = ifmt === 1 ? 2 : 4;
      room = Math.floor(ib.size / w) - h[a + X_IOFF] / w - h[a + X_FIRST];
      for (let i = 0; i < order.length; i++) if (vbTo[i] > vbT[i].size) room = 0;
    } else if (pe.istr) for (let i = 0; i < order.length; i++) {
      const st = -pe.istr[i];
      if (st > 0) room = Math.min(room, Math.ceil((vbT[i].size - vbTo[i]) / st) - h[a + X_FIRST]);   // the last vertex may be cut short
    }
    if (room < n) {
      cumStats.rangeClamp = (cumStats.rangeClamp || 0) + 1;
      note('range', `a draw reads past its ${ifmt ? 'index' : 'vertex'} buffer (${n} asked, ${room} there): clamped`);
      if (room <= 0) { pk.skipped++; return; }
      n = room;
    }
    const pass = ps_.pass;
    const drawPipeObj = dropDs ? noDsP : pe.p;
    if (drawPipeObj !== ps_.curPipe) { pass.setPipeline(drawPipeObj); ps_.curPipe = drawPipeObj; }
    applyVpSc(pass, h, f32, a);
    if (pe.sten && ps_.ref !== (h[a + X_SREF] & 255)) { ps_.ref = h[a + X_SREF] & 255; pass.setStencilReference(ps_.ref); }
    if (pe.blend && ps_.bf !== h[a + X_BF]) {
      const v = ps_.bf = h[a + X_BF];
      blendColor.r = (v >>> 16 & 255) / 255; blendColor.g = (v >>> 8 & 255) / 255; blendColor.b = (v & 255) / 255; blendColor.a = (v >>> 24) / 255;
      pass.setBlendConstant(blendColor);
    }
    let uv = h[a + X_UV], up = h[a + X_UP], moved = false; const um = h[a + X_UM];
    if (T.on) {
      moved = uv !== T.uv || up !== T.up || um !== T.um; T.uv = uv; T.up = up; T.um = um;
      const k = MF.at[a - MF.a0] - 1; if (k >= 0) { uv = MF.uv[k]; up = MF.up[k]; }
    }
    let firstInst = 0;
    if (pe.useDt) {
      firstInst = dtDirectCur;
      for (let k = 0; k < ninst; k++) writeDtSlot(dtDirectCur++, h, uv, up, um);
      if (!ps_.dtBound) { pass.setBindGroup(0, dtBind); ps_.dtBound = true; ps_.uv = -1; }
    } else if (moved || uv !== ps_.uv || up !== ps_.up || um !== ps_.um) {
      uoffs[0] = uv; uoffs[1] = up; uoffs[2] = um;
      pass.setBindGroup(0, ubind, uoffs, 0, 3);
      ps_.uv = uv; ps_.up = up; ps_.um = um; ps_.dtBound = false;
    }
    if (!be) be = getEmptyBind();
    if (be !== ps_.curBind) { pass.setBindGroup(1, be.bg); ps_.curBind = be; }
    // D3D9 lets an instanced draw fetch past the end of its instance stream (the hardware reads zeros, i.e. degenerate
    // instances); WebGPU rejects it and invalidates the whole command buffer, dropping the frame. Draw the instances
    // that fit instead (APEX debris on Official Benchmark High: 15 dropped command buffers per run).
    if (pe.instanced && pe.istr) {
      for (let i = 0; i < order.length; i++) {
        const st = pe.istr[i];
        if (st <= 0) continue;
        const fit = Math.floor((vbT[i].size - vbTo[i]) / st);
        if (fit < ninst) { ninst = fit; pk.instClamp = (pk.instClamp || 0) + 1; }
      }
      if (ninst <= 0) { pk.skipped++; return; }
    }
    for (let i = 0; i < order.length; i++) if (vbB[i] !== vbT[i] || vbO[i] !== vbTo[i]) { pass.setVertexBuffer(i, vbT[i], vbTo[i]); vbB[i] = vbT[i]; vbO[i] = vbTo[i]; }
    // occlusion: every draw inside an open D3D query gets its own WebGPU query slot
    if (q && qset) { if (qN >= QMAX) note('qmax', 'occlusion slots exhausted in a packet'); else { pass.beginOcclusionQuery(qN); q.slots.push(qN++); } }
    if (ifmt) {
      if (ps_.ib !== ib || ps_.ibf !== ifmt) { pass.setIndexBuffer(ib, ifmt === 1 ? 'uint16' : 'uint32'); ps_.ib = ib; ps_.ibf = ifmt; }
      pass.drawIndexed(n, ninst, h[a + X_IOFF] / (ifmt === 1 ? 2 : 4) + h[a + X_FIRST], h[a + X_BASEV] | 0, firstInst);
    } else pass.draw(n, ninst, h[a + X_FIRST], firstInst);
    if (q && qset && q.slots.length && q.slots[q.slots.length - 1] === qN - 1) pass.endOcclusionQuery();
    ps_.draws++;
    pk.draws++;
    pk.directDraws++; cumStats.directDraws++; cumStats.ddDraw++;
  }
  // Scratch arrays for Content-Defined-Chunked GPURenderBundle run scanning (zero per-frame heap churn).
  const runA = new Int32Array(4096);
  const runDh = new Uint32Array(4096);
  const runPe = new Array(4096), runBe = new Array(4096);
  const runIb = new Array(4096), runIbUid = new Uint32Array(4096), runIfmt = new Uint8Array(4096);
  const runCount = new Uint32Array(4096), runFirst = new Uint32Array(4096), runBaseV = new Int32Array(4096);
  const runNvb = new Uint8Array(4096), runArena = new Uint8Array(4096);
  const runVb = new Array(4096 * 8), runVbUid = new Uint32Array(4096 * 8), runVbOff = new Int32Array(4096 * 8);
  const runSig = new Uint32Array(DT_CHUNK_MAX * 24);
  const rbeVbB = new Array(8), rbeVbO = new Int32Array(8);
  const execList = [], toSettle = [];
  function flushExecList(pass) {
    if (!execList.length) return;
    pass.executeBundles(execList);
    pk.execBundles++; cumStats.execBundles++;
    execList.length = 0;
    // WebGPU invalidates pipeline, bindGroups, vertexBuffers and indexBuffer after executeBundles (vp/sc/ref/bf survive).
    ps_.curPipe = null; ps_.curBind = null; ps_.uv = -1; ps_.dtBound = false; ps_.ib = null; vbB.fill(null);
  }
  function emitDirectChunk(pass, h, c0, c1) {
    const need = c1 - c0;
    if (dtDirectCur + need > DT_DIRECT_MAX) {
      // Extremely rare (>16K direct draws in one encoder): flush and re-open pass with same vp/sc/ref/bf.
      const rt = ps_.rt, rtl = ps_.rtl, ds = ps_.ds, srgb = ps_.srgb, rtId = ps_.rtId, dsId = ps_.dsId;
      const hadVp = ps_.vpOk, hadSc = ps_.scOk, ref = ps_.ref, bf = ps_.bf;
      flushEnc();
      openPass(rt, rtl, ds, srgb);
      ps_.rtId = rtId; ps_.dsId = dsId;
      pass = ps_.pass;
      if (hadVp) { pass.setViewport(vpL[0], vpL[1], vpL[2], vpL[3], vpL[4], vpL[5]); ps_.vpOk = true; }
      if (hadSc) { pass.setScissorRect(scL[0], scL[1], scL[2] - scL[0], scL[3] - scL[1]); ps_.scOk = true; }
      if (ref >= 0) { pass.setStencilReference(ref); ps_.ref = ref; }
      if (bf !== -1) { pass.setBlendConstant(blendColor); ps_.bf = bf; }
    }
    if (!ps_.dtBound) { pass.setBindGroup(0, dtBind); ps_.dtBound = true; ps_.uv = -1; }
    for (let k = c0; k < c1; k++) {
      const a = runA[k], pe = runPe[k], be = runBe[k], nvb = runNvb[k], vbBase = k << 3;
      const slot = dtDirectCur++;
      writeDtSlot(slot, h, h[a + X_UV], h[a + X_UP], h[a + X_UM]);
      const pipeObj = (pktDropDs.has(a) && getNoDsPipe(pe)) || pe.p;
      if (pipeObj !== ps_.curPipe) { pass.setPipeline(pipeObj); ps_.curPipe = pipeObj; }
      if (be !== ps_.curBind) { pass.setBindGroup(1, be.bg); ps_.curBind = be; }
      if (nvb === 1) {
        const vb = runVb[vbBase], vo = runVbOff[vbBase];
        if (vbB[0] !== vb || vbO[0] !== vo) { pass.setVertexBuffer(0, vb, vo); vbB[0] = vb; vbO[0] = vo; }
      } else {
        for (let i = 0; i < nvb; i++) {
          const vb = runVb[vbBase + i], vo = runVbOff[vbBase + i];
          if (vbB[i] !== vb || vbO[i] !== vo) { pass.setVertexBuffer(i, vb, vo); vbB[i] = vb; vbO[i] = vo; }
        }
      }
      const ifmt = runIfmt[k];
      if (ifmt) {
        const ib = runIb[k];
        if (ps_.ib !== ib || ps_.ibf !== ifmt) { pass.setIndexBuffer(ib, ifmt === 1 ? 'uint16' : 'uint32'); ps_.ib = ib; ps_.ibf = ifmt; }
        pass.drawIndexed(runCount[k], 1, runFirst[k], runBaseV[k], slot);
      } else {
        pass.draw(runCount[k], 1, runFirst[k], slot);
      }
    }
    pk.directDraws += need; cumStats.directDraws += need;
    return pass;
  }
  // Scan and execute a maximal contiguous run of occlusion-free, non-instanced GPU_DRAW commands sharing pass & dynamic
  // state (rt, rtl, ds, srgb, vp, sc, sref, bf). Single-pass scan marks buffers used and collects unsettled bind groups.
  function drawRun(h, f32, a0, iNext, end) {
    if (pktDeadDraws.has(a0)) return iNext;
    let pe = pipeArr[h[a0 + X_PIPE]];
    if (pe && pe.scn !== scNo) scDrawn(pe);
    if (!pe || !pe.p || !pe.useDt || h[a0 + X_NINST] > 1) { draw(h, f32, a0); return iNext; }
    if (pe.uDiscard && semEvalUniformDiscard(pe.uDiscard, h, f32, curUniBase, h[a0 + X_UP], true)) return iNext;
    const dropDs0 = pktDropDs.has(a0) && !!getNoDsPipe(pe);
    const rtId = h[a0 + X_RT], dsId = dropDs0 ? 0 : h[a0 + X_DS], rtl = h[a0 + X_RTL], srgb = h[a0 + X_SRGB];
    const rt = rtId ? resA[rtId] : null, ds = dsId ? resA[dsId] : null;
    if (!rt && !ds) { pk.skipped++; return iNext; }
    const vp0 = h[a0 + X_VP], vp1 = h[a0 + X_VP + 1], vp2 = h[a0 + X_VP + 2], vp3 = h[a0 + X_VP + 3], vp4 = h[a0 + X_VP + 4], vp5 = h[a0 + X_VP + 5];
    const sc0 = h[a0 + X_SC], sc1 = h[a0 + X_SC + 1], sc2 = h[a0 + X_SC + 2], sc3 = h[a0 + X_SC + 3];
    let needSten = false, runSref = 0, needBlend = false, runBf = 0;
    let runLen = 0, curI = iNext, a = a0;
    const encN = ps_.encN, mark = encN * 65536 + (clearEpoch & 65535);
    toSettle.length = 0;
    for (;;) {
      if (runLen >= 4096) break;
      if (runLen > 0) {
        if (curI >= end || (h[curI] & 255) !== GPU_DRAW) break;
        a = curI + 1;
        if (pktDeadDraws.has(a)) { curI = a + (h[curI] >>> 8); continue; }
        pe = pipeArr[h[a + X_PIPE]];
        if (pe && pe.scn !== scNo) scDrawn(pe);
        if (!pe || !pe.p || !pe.useDt || h[a + X_NINST] > 1) break;
        const dropDsA = pktDropDs.has(a) && !!getNoDsPipe(pe);
        if (dropDsA !== dropDs0) break;
        if (h[a + X_RT] !== rtId || (dropDsA ? 0 : h[a + X_DS]) !== dsId || h[a + X_RTL] !== rtl || h[a + X_SRGB] !== srgb) break;
        if (h[a + X_VP] !== vp0 || h[a + X_VP + 1] !== vp1 || h[a + X_VP + 2] !== vp2 || h[a + X_VP + 3] !== vp3 || h[a + X_VP + 4] !== vp4 || h[a + X_VP + 5] !== vp5) break;
        if (h[a + X_SC] !== sc0 || h[a + X_SC + 1] !== sc1 || h[a + X_SC + 2] !== sc2 || h[a + X_SC + 3] !== sc3) break;
        if (pe.uDiscard && semEvalUniformDiscard(pe.uDiscard, h, f32, curUniBase, h[a + X_UP], true)) {
          curI = a + (h[curI] >>> 8);
          continue;
        }
      }
      if (pe.sten) {
        const sr = h[a + X_SREF] & 255;
        if (!needSten) { needSten = true; runSref = sr; }
        else if (sr !== runSref) break;
      }
      if (pe.blend) {
        const bf = h[a + X_BF];
        if (!needBlend) { needBlend = true; runBf = bf; }
        else if (bf !== runBf) break;
      }
      const bid = pe.emptyBinds ? 0 : h[a + X_BINDS];
      const baseBe = bid ? bindArr[bid] : getEmptyBind();
      if (!baseBe) break;
      if (baseBe.evicted) rebuildBind(baseBe);
      const be = bindForPipe(baseBe, pe);
      if (pe.bgl && be.bgl !== pe.bgl) break;          // draw() reports it
      const order = pe.order, nvb = order.length, smask = h[a + X_SMASK], vbBase = runLen << 3;
      let ok = true, usesArena = 0;
      if (pe.s1 >= 0 && smask === pe.s1mask) {
        const id = h[a + X_STREAM];
        if (id) {
          const b = bufsA[id];
          if (!b) ok = false;
          else if (h[a + X_STREAM + 1] > b.size) ok = false;      // out of range: draw() clamps it
          else { b.used = encN; if (b.dyn) usesArena = 1; runVb[vbBase] = b.buf; runVbUid[vbBase] = b.uid; runVbOff[vbBase] = h[a + X_STREAM + 1]; }
        } else { usesArena = 1; runVb[vbBase] = vbuf; runVbUid[vbBase] = vbufUid; runVbOff[vbBase] = h[a + X_STREAM + 1]; }
      } else {
        for (let j = 0; j < nvb; j++) {
          const s = order[j], off = a + X_STREAM + 2 * popc(smask & ((1 << s) - 1)), id = h[off];
          if (id) {
            const b = bufsA[id];
            if (!b || h[off + 1] > b.size) { ok = false; break; }
            b.used = encN; if (b.dyn) usesArena = 1; runVb[vbBase + j] = b.buf; runVbUid[vbBase + j] = b.uid; runVbOff[vbBase + j] = h[off + 1];
          } else { usesArena = 1; runVb[vbBase + j] = vbuf; runVbUid[vbBase + j] = vbufUid; runVbOff[vbBase + j] = h[off + 1]; }
        }
      }
      if (!ok) break;
      const ifmt = h[a + X_IFMT];
      let ib = null, ibUid = 0, first = h[a + X_FIRST], baseV = 0, ibSize = icap;
      if (ifmt) {
        const id = h[a + X_IB];
        if (id) { const b = bufsA[id]; if (!b) break; b.used = encN; if (b.dyn) usesArena = 1; ib = b.buf; ibUid = b.uid; ibSize = b.size; }
        else { usesArena = 1; ib = ibuf; ibUid = ibufUid; }
        first = h[a + X_IOFF] / (ifmt === 1 ? 2 : 4) + first;
        baseV = h[a + X_BASEV] | 0;
        if ((first + h[a + X_COUNT]) * (ifmt === 1 ? 2 : 4) > ibSize) break;       // out of range: draw() clamps it
      } else if (pe.istr) {
        for (let j = 0; ok && j < nvb; j++) {
          const st = -pe.istr[j];
          if (st > 0 && first + h[a + X_COUNT] > Math.ceil((runVb[vbBase + j].size - runVbOff[vbBase + j]) / st)) ok = false;
        }
        if (!ok) break;
      }
      if (be.imgs.length && be.mark !== mark) toSettle.push(be);
      const count = h[a + X_COUNT];
      if (!usesArena) {
        let dh = Math.imul(0x811c9dc5 ^ pe.uid, 0x01000193);
        dh = Math.imul(dh ^ be.uid, 0x01000193);
        dh = Math.imul(dh ^ ibUid ^ (ifmt << 24), 0x01000193);
        dh = Math.imul(dh ^ count ^ (first << 11) ^ baseV, 0x01000193);
        if (nvb === 1) dh = Math.imul(dh ^ runVbUid[vbBase] ^ runVbOff[vbBase], 0x01000193);
        else for (let j = 0; j < nvb; j++) dh = Math.imul(dh ^ runVbUid[vbBase + j] ^ runVbOff[vbBase + j], 0x01000193);
        runDh[runLen] = dh >>> 0;
      }
      runA[runLen] = a; runArena[runLen] = usesArena;
      runPe[runLen] = pe; runBe[runLen] = be;
      runIb[runLen] = ib; runIbUid[runLen] = ibUid; runIfmt[runLen] = ifmt;
      runCount[runLen] = count; runFirst[runLen] = first; runBaseV[runLen] = baseV; runNvb[runLen] = nvb;
      if (runLen > 0) curI = a + (h[curI] >>> 8);
      runLen++;
    }
    if (runLen === 0) {
      draw(h, f32, a0);
      return iNext;
    }
    // 1. Settle any pending clears on sampled images BEFORE opening/ensuring this pass (settle() opens/ends its own pass).
    for (let k = 0; k < toSettle.length; k++) {
      const be = toSettle[k];
      if (be.mark !== ps_.encN * 65536 + (clearEpoch & 65535)) {
        for (const img of be.imgs) { if (img.clear.size) settle(img); img.used = ps_.encN; img.lastFrame = frameNo; }
        be.mark = ps_.encN * 65536 + (clearEpoch & 65535);
      }
    }
    // 2. Ensure render pass & set dynamic pass state (viewport, scissor, stencilRef, blendConstant) ONCE for the entire run.
    if (!ps_.pass || rtId !== ps_.rtId || dsId !== ps_.dsId || rtl !== ps_.rtl || srgb !== ps_.srgb) {
      openPass(rt, rtl, ds, srgb, a0);
      ps_.rtId = rtId; ps_.dsId = dsId;
    }
    let pass = ps_.pass;
    applyVpSc(pass, h, f32, a0);
    if (needSten && ps_.stencilSurface) ps_.stencilSurface.stencilLive = true;
    if (needSten && ps_.ref !== runSref) { ps_.ref = runSref; pass.setStencilReference(runSref); }
    if (needBlend && ps_.bf !== runBf) {
      ps_.bf = runBf;
      blendColor.r = (runBf >>> 16 & 255) / 255; blendColor.g = (runBf >>> 8 & 255) / 255; blendColor.b = (runBf & 255) / 255; blendColor.a = (runBf >>> 24) / 255;
      pass.setBlendConstant(blendColor);
    }
    // Short runs (1..5 draws) or phantom-DS dropped runs: emit directly in one chunk & advance curI.
    if (runLen < 6 || dropDs0) {
      cumStats.ddShortRun += runLen;
      emitDirectChunk(pass, h, 0, runLen);
      ps_.draws += runLen;
      pk.draws += runLen;
      return curI;
    }
    const colorFmt = rt && rt.tex ? targetFmt(rt, srgb) : '';
    const depthFmt = ds ? ds.fmt : '';
    const fmtHash = (rt && rt.tex ? ((rt.gf << 1) | (srgb ? 1 : 0) | 128) : 0) | ((ds ? (ds.gf + 1) : 0) << 8);
    const seed1 = Math.imul(0x811c9dc5 ^ fmtHash ^ (dtBindUid << 11), 0x01000193);
    const seed2 = Math.imul(0x9e3779b9 ^ (fmtHash << 7) ^ dtBindUid, 0x85ebca6b);
    execList.length = 0;

    // 3. Partition into Content-Defined Chunks (6..48 draws) excluding dynamic/arena draws.
    let c0 = 0;
    while (c0 < runLen) {
      if (runArena[c0]) {
        let c1 = c0 + 1;
        while (c1 < runLen && runArena[c1]) c1++;
        cumStats.ddArena += c1 - c0;
        flushExecList(pass);
        pass = emitDirectChunk(pass, h, c0, c1);
        c0 = c1;
        continue;
      }
      let c1 = c0 + 1;
      while (c1 < runLen && !runArena[c1]) {
        const clen = c1 - c0;
        if (clen >= 48) break;
        if (clen >= 12 && (runDh[c1 - 1] & 15) === 0) break;
        if (clen >= 20 && runPe[c1].uid !== runPe[c1 - 1].uid) break;
        c1++;
      }
      if (c1 < runLen && !runArena[c1]) {
        let rem = 0;
        while (c1 + rem < runLen && !runArena[c1 + rem] && rem < 6) rem++;
        if (rem < 6 && (c1 + rem === runLen || runArena[c1 + rem]) && (c1 + rem - c0) <= DT_CHUNK_MAX) c1 += rem;
      }
      const clen = c1 - c0;
      if (clen < 6) {
        cumStats.ddSmallChunk += clen;
        flushExecList(pass);
        pass = emitDirectChunk(pass, h, c0, c1);
        c0 = c1;
        continue;
      }
      // Build exact signature + numeric 53-bit key (zero string allocations, zero collision risk).
      let h1 = Math.imul(seed1 ^ clen, 0x01000193), h2 = Math.imul(seed2 ^ clen, 0x85ebca6b), sp = 0;
      for (let k = c0; k < c1; k++) {
        const pU = runPe[k].uid, bU = runBe[k].uid, iU = runIbUid[k], ifm = runIfmt[k];
        const cnt = runCount[k], fst = runFirst[k], bv = runBaseV[k] >>> 0, nvb = runNvb[k], vbBase = k << 3;
        runSig[sp++] = pU; runSig[sp++] = bU; runSig[sp++] = iU; runSig[sp++] = (ifm << 8) | nvb;
        runSig[sp++] = cnt; runSig[sp++] = fst; runSig[sp++] = bv;
        h1 = Math.imul(h1 ^ runDh[k], 0x01000193);
        h2 = Math.imul(h2 ^ pU ^ (bU << 7) ^ cnt ^ (fst << 13), 0x85ebca6b);
        if (nvb === 1) {
          const vu = runVbUid[vbBase], vo = runVbOff[vbBase] >>> 0;
          runSig[sp++] = vu; runSig[sp++] = vo;
          h2 = Math.imul(h2 ^ vu ^ (vo << 5), 0x85ebca6b);
        } else {
          for (let j = 0; j < nvb; j++) {
            const vu = runVbUid[vbBase + j], vo = runVbOff[vbBase + j] >>> 0;
            runSig[sp++] = vu; runSig[sp++] = vo;
            h2 = Math.imul(h2 ^ vu ^ (vo << 5), 0x85ebca6b);
          }
        }
      }
      const key = (h1 & 0x1fffff) * 4294967296 + (h2 >>> 0);
      let entry = bundleCache.get(key);
      if (entry) {
        let match = entry.lastEncN !== ps_.encN && entry.sig.length === sp && entry.fmtHash === fmtHash && entry.dtBindUid === dtBindUid;
        if (match) for (let j = 0; j < sp; j++) if (entry.sig[j] !== runSig[j]) { match = false; break; }
        if (match) {
          // Zero-mutation hit: just stamp lastEncN and write fresh per-frame uniform offsets into this bundle's permanent Draw-Table slice.
          entry.lastEncN = ps_.encN;
          const base = entry.slotBase;
          for (let k = 0; k < clen; k++) {
            const a = runA[c0 + k];
            writeDtSlot(base + k, h, h[a + X_UV], h[a + X_UP], h[a + X_UM]);
          }
          dtDirtyBits[entry.blockId >>> 5] |= 1 << (entry.blockId & 31);
          dtDirtyAny = true;
          execList.push(entry.bundle);
          pk.bundleHits++; cumStats.bundleHits++; pk.bundleDraws += clen; cumStats.bundleDraws += clen;
          c0 = c1;
          continue;
        }
        // Same chunk repeated twice in one encoder (or hash collision): run direct without clobbering slots.
        cumStats.ddDupEnc += clen;
        flushExecList(pass);
        pass = emitDirectChunk(pass, h, c0, c1);
        c0 = c1;
        continue;
      }
      // Cache miss: 2-generation admission filter avoids building GPURenderBundles for 1-2 frame transient fly-through chunks.
      const sc = (seenCur.get(key) || seenPrev.get(key) || 0) + 1;
      const needHits = clen >= 12 ? 2 : 3;
      if (sc < needHits) {
        if (seenCur.size > 4096) { seenPrev = seenCur; seenCur = new Map(); }
        seenCur.set(key, sc);
        flushExecList(pass);
        pass = emitDirectChunk(pass, h, c0, c1);
        pk.bundleFirstSeen++; cumStats.bundleFirstSeen++; cumStats.ddFirstSeen += clen;
        if (evictedKeys.has(key)) cumStats.ddFsEvicted += clen;
        for (let k = c0; k < c1; k++) {
          const a = runA[k];
          let hot = runIfmt[k] && h[a + X_IB] && (bufsA[h[a + X_IB]]?.wrEnc ?? -9) >= ps_.encN - 1;
          for (let j = 0; !hot && j < runNvb[k]; j++) {
            const pe = runPe[k], smask = h[a + X_SMASK], id = h[a + X_STREAM + 2 * popc(smask & ((1 << pe.order[j]) - 1))];
            hot = id && (bufsA[id]?.wrEnc ?? -9) >= ps_.encN - 1;
          }
          if (hot) cumStats.ddFirstHot++;
        }
        c0 = c1;
        continue;
      }
      seenCur.delete(key); seenPrev.delete(key);
      cumStats.ddFsAdmit += (needHits - 1) * clen;
      const blockId = allocBundleBlock();
      if (blockId < 0) {
        cumStats.ddNoBlock += clen;
        flushExecList(pass);
        pass = emitDirectChunk(pass, h, c0, c1);
        c0 = c1;
        continue;
      }
      const slotBase = DT_DIRECT_MAX + blockId * DT_CHUNK_MAX;
      const rbe = device.createRenderBundleEncoder({
        colorFormats: colorFmt ? [colorFmt] : [],
        depthStencilFormat: depthFmt || undefined,
      });
      rbe.setBindGroup(0, dtBind);
      let cPipe = null, cBind = null, cIb = null, cIbf = 0;
      rbeVbB.fill(null);
      const refSet = new Set();
      for (let k = 0; k < clen; k++) {
        const idx = c0 + k, a = runA[idx], peK = runPe[idx], beK = runBe[idx], nvb = runNvb[idx], vbBase = idx << 3;
        const slot = slotBase + k;
        writeDtSlot(slot, h, h[a + X_UV], h[a + X_UP], h[a + X_UM]);
        refSet.add(peK.uid); refSet.add(beK.uid);
        if (peK.p !== cPipe) { rbe.setPipeline(peK.p); cPipe = peK.p; }
        if (beK !== cBind) { rbe.setBindGroup(1, beK.bg); cBind = beK; }
        for (let j = 0; j < nvb; j++) {
          const vb = runVb[vbBase + j], vo = runVbOff[vbBase + j];
          refSet.add(runVbUid[vbBase + j]);
          if (rbeVbB[j] !== vb || rbeVbO[j] !== vo) { rbe.setVertexBuffer(j, vb, vo); rbeVbB[j] = vb; rbeVbO[j] = vo; }
        }
        const ifm = runIfmt[idx];
        if (ifm) {
          const ib = runIb[idx];
          refSet.add(runIbUid[idx]);
          if (cIb !== ib || cIbf !== ifm) { rbe.setIndexBuffer(ib, ifm === 1 ? 'uint16' : 'uint32'); cIb = ib; cIbf = ifm; }
          rbe.drawIndexed(runCount[idx], 1, runFirst[idx], runBaseV[idx], slot);
        } else {
          rbe.draw(runCount[idx], 1, runFirst[idx], slot);
        }
      }
      const bundle = rbe.finish();
      const refs = [...refSet];
      entry = { key, bundle, blockId, slotBase, len: clen, fmtHash, dtBindUid, sig: runSig.slice(0, sp), refs, lastEncN: ps_.encN };
      bundleCache.set(key, entry);
      blockEntry[blockId] = entry;
      for (let j = 0; j < refs.length; j++) {
        let s = bundleRefs.get(refs[j]);
        if (!s) bundleRefs.set(refs[j], s = new Set());
        s.add(entry);
      }
      dtDirtyBits[blockId >>> 5] |= 1 << (blockId & 31);
      dtDirtyAny = true;
      execList.push(bundle);
      pk.bundleMisses++; cumStats.bundleMisses++; pk.bundleBuilds++; cumStats.bundleBuilds++; pk.bundleDraws += clen; cumStats.bundleDraws += clen;
      c0 = c1;
    }
    flushExecList(pass);
    ps_.draws += runLen;
    pk.draws += runLen;
    return curI;
  }
  const vbT = new Array(8), vbTo = new Int32Array(8);
  const popc = x => { x -= x >>> 1 & 0x55555555; x = (x & 0x33333333) + (x >>> 2 & 0x33333333); return ((x + (x >>> 4) & 0x0f0f0f0f) * 0x01010101) >>> 24; };

  // ---- queries: occlusion counts resolved per packet; results written to the guest in submission order -------------
  const QMAX = 4096;
  let qset = null;
  try { qset = device.createQuerySet({ type: 'occlusion', count: QMAX }); }
  catch (e) { note('noqset', 'occlusion QuerySet unavailable: reporting queries as visible (' + (e?.message || e) + ')'); }
  let qN = 0, qResolved = 0, qOpen = [], qChain = Promise.resolve(), qInFlight = 0, readsInFlight = 0;
  const qById = new Map();
  const qBufPool = [];       // recycled {rb, mb, cap} pairs (unmapped and idle)
  const qCounts = new Uint32Array(QMAX);
  function acquireQBufs(count) {
    for (let i = qBufPool.length - 1; i >= 0; i--) {
      if (qBufPool[i].cap >= count) return qBufPool.splice(i, 1)[0];
    }
    const cap = Math.max(count, 256);
    return {
      cap,
      rb: device.createBuffer({ size: cap * 8, usage: GPUBufferUsage.QUERY_RESOLVE | GPUBufferUsage.COPY_SRC }),
      mb: device.createBuffer({ size: cap * 8, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST }),
    };
  }
  function resolveQueries() {
    if (!qset || qN === qResolved) return;
    const first = qResolved, count = qN - first;
    const pair = acquireQBufs(count);
    cumStats.qResolves++; cumStats.qResolvedSlots += count;
    ps_.enc.resolveQuerySet(qset, first, count, pair.rb, 0);
    ps_.enc.copyBufferToBuffer(pair.rb, 0, pair.mb, 0, count * 8);
    qResolved = qN;
    qMaps.push({ first, count, mb: pair.mb, rb: pair.rb, cap: pair.cap });
  }
  let qMaps = [];
  const bumpQueries = () => { if (lost) return; Atomics.add(M.HEAP32, box + B_QUERIES, 1); ringNotify(M.HEAP32, box, B_QUERIES); };
  // At the end of a packet: kick off mapAsync immediately (pipelined across frames), then write back results in order.
  function finishQueries() {
    const maps = qMaps; qMaps = [];
    const ends = qPending.splice(0);
    if (!maps.length && !ends.length) { qN = qResolved = 0; return; }
    qN = qResolved = 0;
    // flushEnc started each mapAsync right after its submit, so readback overlaps the next frame instead of serializing behind qChain.
    const mapProms = maps.map(m => m.ready);
    // Only allocate an onSubmittedWorkDone fence when there are no readback buffers (event-only queries).
    const done = maps.length ? null : onLoss.wait(device.queue.onSubmittedWorkDone().then(() => true, () => false));
    if (ends.length) qLiveEnds.add(ends);
    qInFlight++;
    qChain = qChain.then(async () => {
      // WebGPU occlusion queries are boolean-only on backends like Apple Metal (0 or 1, never a pixel count);
      // D3D9 games with a pixel visibility threshold treat 1 as occluded, so map boolean 1 to a representative count.
      const mapped = await Promise.all(mapProms);
      if (lost) {
        qLiveEnds.delete(ends);
        for (let mi = 0; mi < maps.length; mi++) {
          const m = maps[mi];
          if (mapped[mi]) { try { m.mb.unmap(); } catch {} }
          try { m.mb.destroy(); } catch {}
          try { m.rb.destroy(); } catch {}
        }
        return;
      }
      for (let mi = 0; mi < maps.length; mi++) {
        const m = maps[mi];
        if (mapped[mi]) {
          const v = new Uint32Array(m.mb.getMappedRange(0, m.count * 8));
          for (let i = 0; i < m.count; i++) {
            const lo = v[i * 2], hi = v[i * 2 + 1];
            qCounts[m.first + i] = (hi === 0 && lo === 1) ? 1024 : (hi ? 0xfffffffe : lo);
          }
          m.mb.unmap();
          if (qBufPool.length < 16) qBufPool.push({ rb: m.rb, mb: m.mb, cap: m.cap });
          else { m.mb.destroy(); m.rb.destroy(); }
        } else {
          qCounts.fill(0, m.first, m.first + m.count);
          m.mb.destroy(); m.rb.destroy();
        }
      }
      if (done) await done;
      if (lost) { qLiveEnds.delete(ends); return; }
      qLiveEnds.delete(ends);
      for (let ei = 0; ei < ends.length; ei++) {
        const e = ends[ei];
        if (e.kind === 1) {
          let sum = e.baseSum;
          const sl = e.slots;
          for (let si = 0; si < sl.length; si++) sum += qCounts[sl[si]];
          // Cap below 0xFFFFFFFF (host Q_UNSET sentinel distinguishing never-completed from genuine 0 occluded).
          const val = qset ? Math.min(sum >>> 0, 0xfffffffe) : 1024;
          writeGuest32(e.ptr, val);
        }
        bumpQueries();
      }
    }).catch(e => { qLiveEnds.delete(ends); if (!lost) report('gpu.js: query results: ' + e.message); }).finally(() => { qInFlight--; });
  }
  function query(h, a) {
    const id = h[a], op = h[a + 1], ptr = h[a + 2];
    if (op === 0) {
      let q = qById.get(id);
      if (q) { q.slots.length = 0; q.sum = 0; q.ptr = 0; }
      else { q = { id, slots: [], sum: 0, ptr: 0 }; qById.set(id, q); }
      if (qOpen.length) note('qnest', 'overlapping occlusion queries: draws count for the newest only');
      qOpen.push(q);
    } else if (op === 1) {
      const q = qById.get(id) || { id, slots: [], sum: 0, ptr: 0 };
      if (qOpen.length && qOpen[qOpen.length - 1] === q) qOpen.pop();
      else { const idx = qOpen.indexOf(q); if (idx >= 0) qOpen.splice(idx, 1); }
      // Snapshot immutable per-issue slots/baseSum/ptr so frame N+1's BEGIN on the same query id cannot clobber in-flight readback.
      if (ptr) qPending.push({ kind: 1, slots: q.slots.slice(), baseSum: q.sum, ptr });
      else qPending.push({ kind: 2 }); // BEGIN-restart implicit END still incremented host queries_sent
      q.slots.length = 0;
      q.sum = 0;
    } else qPending.push({ kind: 2 });
  }
  // An occlusion query still open at the end of a packet: its slots are renumbered next packet, so its draws so far count
  // as visible (one sample each). UNKNOWN fidelity; Mafia II's queries (census: CreateQuery type 9) are per-frame.
  function carryQueries() {
    for (const q of qOpen) if (q.slots.length) {
      note('qspan', 'an occlusion query spans packets: its earlier draws count as visible');
      q.sum += q.slots.length; q.slots = [];
    }
  }

  // ---- buffers --------------------------------------------------------------------------------------------
  const pool = [];          // retired GPUBuffers by size, reusable once their encoder was submitted
  const POOL_MAX_COUNT = 64, POOL_MAX_BYTES = 32 << 20;
  let poolBytes = 0;
  let blobStage = null, cpuBlobStage = null, blobStageCap = 0, blobStageOff = 0;
  function stageBufData(b, off, u8, srcOff, n, isPre) {
    if (!blobStage || blobStageOff + n > blobStageCap) {
      if (blobStage && blobStageOff > 0) flushEnc();
      const need = Math.max(blobStageOff + n, 1 << 20);
      if (!blobStage || need > blobStageCap) {
        blobStage?.destroy();
        blobStageCap = Math.max(need, blobStageCap * 2, 1 << 20);
        blobStage = device.createBuffer({ size: blobStageCap, usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST });
        cpuBlobStage = new Uint8Array(blobStageCap);
        blobStageOff = 0;
      }
    }
    const stOff = blobStageOff;
    blobStageOff += n;
    cpuBlobStage.set(u8.subarray(srcOff, srcOff + n), stOff);
    if (isPre) {
      preEnc().copyBufferToBuffer(blobStage, stOff, b.buf, off, n);
      b.preEnc = ps_.encN;
      cumStats.preStageCopies++;
    } else {
      enc().copyBufferToBuffer(blobStage, stOff, b.buf, off, n);
      b.copiedEnc = ps_.encN;
    }
  }
  const VERSION_MAX_BYTES = 64 << 10;
  function newBuf(size, kind) {
    const usage = (kind ? GPUBufferUsage.INDEX : GPUBufferUsage.VERTEX) | GPUBufferUsage.COPY_DST | GPUBufferUsage.COPY_SRC;
    for (let i = 0; i < pool.length; i++) {
      const p = pool[i];
      if (p.size === size && p.kind === kind && p.encN < ps_.encN) {
        pool.splice(i, 1);
        poolBytes -= p.size;
        return p.buf;
      }
    }
    createdBuffers++;
    return device.createBuffer({ size: Math.max(4, size), usage });
  }
  function bufData(h, u8, blob, a) {
    const b = bufsA[h[a]];
    if (!b) return;
    const off = h[a + 1], n = h[a + 2], boff = h[a + 3], flags = h[a + 4];
    if (!n) return;
    rnGfxSnowMirror(h[a], b, off, u8, blob, boff, n);
    // Small index buffers are often submitted in full, unchanged, between two draws.
    // Reuse the CPU mirror already kept for the full-cover test. Compare every byte.
    if (off === 0 && n <= 4096) {
      const src = blob + boff;
      if (b.head && b.head.length === n && n === b.size) {
        let i = 0;
        while (i < n && b.head[i] === u8[src + i]) i++;
        if (i === n) return;
      }
      b.head = u8.slice(src, src + n);
    } else if (b.head && off < b.head.byteLength) b.head = null;
    cumStats.bdCalls++; cumStats.bdBytes += n; b.wrEnc = ps_.encN;
    if (flags & 0x2000) cumStats.bdFlagDiscard++;
    if (flags & 0x1000) cumStats.bdFlagNoOverwrite++;
    if (b.used === ps_.encN) cumStats.bdUsedThisEnc++;
    // Coalesced staging via shared blobStage: preEnc runs before ps_.enc in ONE queue.submit([preEnc, enc]) without ever
    // splitting an open render pass or calling flushEnc(). Handles unused locks, D3DLOCK_NOOVERWRITE, and pooled DISCARD renames.
    if ((off & 3) === 0 && (n & 3) === 0 && n <= (2 << 20)) {
      if (b.copiedEnc !== ps_.encN && (b.used !== ps_.encN || (flags & 0x1000))) {
        cumStats.bdPre++;
        stageBufData(b, off, u8, blob + boff, n, true);
        return;
      }
      // A plain lock after a draw would split the pass to copy into the live buffer.
      // Version small buffers in preEnc instead. Earlier draws keep their old binding.
      // preEnc sees all previous bytes only if no write was recorded in the main encoder.
      const preserve = !(flags & 0x2000);
      if (b.used === ps_.encN && (!preserve || (ps_.pass && b.copiedEnc !== ps_.encN &&
          b.size <= VERSION_MAX_BYTES && pool.length < POOL_MAX_COUNT && poolBytes + b.size <= POOL_MAX_BYTES))) {
        const old = b.buf;
        evictBundlesFor(b.uid);
        pool.push({ buf: b.buf, size: b.size, kind: b.kind, encN: ps_.encN });
        poolBytes += b.size;
        b.buf = newBuf(b.size, b.kind);
        b.uid = nextUid++;
        b.used = 0; b.copiedEnc = 0; b.preEnc = 0; b.dyn = 1;
        if (preserve) {
          if (off) preEnc().copyBufferToBuffer(old, 0, b.buf, 0, off);
          const tail = off + n;
          if (tail < b.size) preEnc().copyBufferToBuffer(old, tail, b.buf, tail, b.size - tail);
        } else cumStats.discardRenames++;
        cumStats.bdRename++;
        stageBufData(b, off, u8, blob + boff, n, true);
        return;
      }
      if (useBundle) {
        cumStats.bdInPass++;
        endPass();
        stageBufData(b, off, u8, blob + boff, n, false);
        return;
      }
    }
    if (b.copiedEnc === ps_.encN || b.preEnc === ps_.encN) flushEnc();
    if (b.used === ps_.encN) {
      if (flags & 0x2000) {                         // DISCARD: earlier draws keep the old contents (rename)
        evictBundlesFor(b.uid);
        pool.push({ buf: b.buf, size: b.size, kind: b.kind, encN: ps_.encN });
        poolBytes += b.size;
        b.buf = newBuf(b.size, b.kind);
        b.uid = nextUid++;
        b.used = 0; b.dyn = 1;
      } else if (!(flags & 0x1000)) {               // plain lock of a buffer a recorded draw reads
        flushEnc();
        if (T.on) {
          const old = b.buf, e = device.createCommandEncoder(); pool.push({ buf: old, size: b.size, kind: b.kind, encN: ps_.encN }); poolBytes += b.size;
          b.buf = newBuf(b.size, b.kind); b.uid = nextUid++; b.used = 0; b.dyn = 1;
          e.copyBufferToBuffer(old, 0, b.buf, 0, b.size); device.queue.submit([e.finish()]); cumStats.midCopies = (cumStats.midCopies || 0) + 1;
        }
      }
    }
    cumStats.bdFallback++; cumStats.wbBufDirect += n;
    qWriteBuf(b.buf, off, u8, blob + boff, n);
  }

  // ---- packet arenas ---------------------------------------------------------------------------------------
  function grow(cap, need, usage) {
    if (need <= cap) return null;
    cap = Math.max(need, cap * 2, 1 << 20);
    return device.createBuffer({ size: cap + 3 & ~3, usage: usage | GPUBufferUsage.COPY_DST });
  }
  function upload(s, twice) {
    const h = M.HEAPU32, u8 = M.HEAPU8;
    const vtx = h[s + 2], nvtx = h[s + 3] + 3 & ~3, idx = h[s + 4], nidx = h[s + 5], uni = h[s + 6], nuni = h[s + 7];
    let b;
    if ((b = grow(vcap, nvtx + 4, GPUBufferUsage.VERTEX)) || !vbuf) {
      if (vbuf) { evictBundlesFor(vbufUid); vbuf.destroy(); }
      vbuf = b || device.createBuffer({ size: 1 << 20, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST });
      vcap = vbuf.size; vbufUid = nextUid++;
    }
    if ((b = grow(icap, nidx + 4, GPUBufferUsage.INDEX)) || !ibuf) {
      if (ibuf) { evictBundlesFor(ibufUid); ibuf.destroy(); }
      ibuf = b || device.createBuffer({ size: 1 << 20, usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST });
      icap = ibuf.size; ibufUid = nextUid++;
    }
    const uUsage = GPUBufferUsage.UNIFORM | (useBundle ? GPUBufferUsage.STORAGE : 0);
    const uInit = useBundle ? (8 << 20) : (1 << 20);
    if ((b = grow(ucap, Math.max((twice ? MF.base + 4 * MF.outN : nuni) + GPU_VC_BYTES, ubuf ? 0 : uInit), uUsage)) || !ubuf) {   // slack: a block's window may run past the arena
      if (ubuf) { clearBundles(); ubuf.destroy(); }
      ubuf = b || device.createBuffer({ size: uInit, usage: uUsage | GPUBufferUsage.COPY_DST }); ucap = ubuf.size;
      ubind = device.createBindGroup({ layout: drawBgl, entries: [{ binding: 0, resource: { buffer: ubuf, size: GPU_VC_BYTES } },
        { binding: 1, resource: { buffer: ubuf, size: GPU_PC_BYTES } }, { binding: 2, resource: { buffer: ubuf, size: GPU_UM_BYTES } }] });
      if (useBundle) {
        dtBind = device.createBindGroup({ layout: dtBgl, entries: [{ binding: 0, resource: { buffer: dtDescBuf } }, { binding: 1, resource: { buffer: ubuf } }] });
        dtBindUid = nextUid++;
      }
      ps_.uv = -1; ps_.dtBound = false;
    }
    cumStats.wbVtx += nvtx; cumStats.wbIdx += nidx; cumStats.wbUni += nuni;
    if (nvtx) qWriteBuf(vbuf, 0, u8, vtx, nvtx);
    if (nidx) qWriteBuf(ibuf, 0, u8, idx, nidx + 3 & ~3);
    if (nuni) qWriteBuf(ubuf, 0, u8, uni, nuni);
    if (twice && MF.outN) { cumStats.wbUni += 4 * MF.outN; device.queue.writeBuffer(ubuf, MF.base, MF.out, 0, MF.outN); }
  }

  function uploadTexBytes(img, level, layer, x, y, w, th, d, bpr, u8, p, byteLen) {
    if (img.pending) {
      // The mailbox and the restore scratch buffer are both recycled. Retain only
      // the last complete write per subresource. A partial write ends deferral.
      if (!x && !y && d === 1 && w === lvlW(img, level) && th === lvlH(img, level)) {
        const key = layer * img.levels + level;
        const bytes = new Uint8Array(u8.subarray(p, p + byteLen));
        cumStats.lazyStagedBytes += bytes.length - (img.pending.get(key)?.bytes.length || 0);
        img.pending.set(key, { level, layer, w, th, bpr, bytes });
        return;
      }
      finishPending(img, true);
    }
    const rows = (img.bc || img.bcSw) ? Math.ceil(th / 4) : th;
    if (img.bc) {
      w = Math.min(Math.ceil(w / 4) * 4, Math.ceil(lvlW(img, level) / 4) * 4 - x);
      th = Math.min(rows * 4, Math.ceil(lvlH(img, level) / 4) * 4 - y);
    }
    if (img.astc) {
      if (w <= 0 || th <= 0) return;
      const i = level * img.layers + layer, t0 = performance.now(), sa = cumStats.astc;
      if (!img.astcInit[i]) { if (x || y || w < lvlW(img, level) || th < lvlH(img, level)) astcBlack(img, level, layer); else { img.astcInit[i] = 1; img.astcTodo--; } }
      device.queue.writeTexture({ texture: img.tex, mipLevel: level, origin: [x, y, layer] },
        ASTC.fromBc1(u8, p, bpr, w, th), { bytesPerRow: w * 4, rowsPerImage: th / 4 }, [w, th, 1]);
      sa.uploads++; sa.upBytes += w * th / 2; sa.ms += performance.now() - t0;
      return;
    }
    if (img.etc) {
      if (w <= 0 || th <= 0) return;
      const t0 = performance.now(), se = cumStats.etc2;
      const bx = Math.ceil(w / 4), by = Math.ceil(th / 4);
      if (bx <= 0 || by <= 0) return;
      if (etcUsed >= (etcConv.ringSlots || 2048) - 8) flushEnc();
      const dstBpr = (bx * 16 + 255) & ~255;
      const needSrc = (by - 1) * bpr + bx * 16;
      const srcSize = Math.max(256, (Math.max(byteLen, needSrc) + 3) & ~3);
      const dstSize = Math.max(256, by * dstBpr);
      const srcBuf = device.createBuffer({ size: srcSize, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST });
      const dstBuf = device.createBuffer({ size: dstSize, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC });
      if ((byteLen & 3) === 0 && (bpr & 3) === 0 && needSrc <= byteLen && p + byteLen <= u8.byteLength) {
        qWriteBuf(srcBuf, 0, u8, p, byteLen);
      } else {
        const pad = new Uint8Array(srcSize);
        pad.set(u8.subarray(p, Math.min(u8.byteLength, p + byteLen)));
        device.queue.writeBuffer(srcBuf, 0, pad);
      }
      etcConv.convert(preEnc(), { gf: img.gf, srcBuffer: srcBuf, srcOffset: 0, srcBytesPerRow: bpr, blocksX: bx, blocksY: by, dstBuffer: dstBuf, dstOffset: 0, dstBytesPerRow: dstBpr });
      preEnc().copyBufferToTexture({ buffer: dstBuf, bytesPerRow: dstBpr, rowsPerImage: by }, { texture: img.tex, mipLevel: level, origin: [x, y, layer] }, [w, th, 1]);
      etcDying.push(srcBuf, dstBuf);
      etcUsed++;
      se.uploads++; se.upBytes += byteLen; se.ms += performance.now() - t0;
      return;
    }
    if (img.bcSw) {
      const rgba = decodeBc(img.bcSw, u8, p, bpr, w, th, d);
      device.queue.writeTexture({ texture: img.tex, mipLevel: level, origin: [x, y, layer] },
        rgba, { bytesPerRow: w * 4, rowsPerImage: th }, [w, th, d]);
      return;
    }
    if (img.swz) device.queue.writeTexture({ texture: img.tex, mipLevel: level, origin: [x, y, layer] },
      swapRB(u8, p, byteLen), { bytesPerRow: bpr, rowsPerImage: rows }, [w, th, d]);
    else qWriteTex({ texture: img.tex, mipLevel: level, origin: [x, y, layer] },
      u8, p, byteLen, { bytesPerRow: bpr, rowsPerImage: rows }, [w, th, d]);
  }
  function texData(h, u8, blob, a) {
    const img = res.get(h[a]);
    if (!img || (!img.tex && !img.pending)) { note('texdata', `data for unknown texture ${h[a]}`); return; }
    if (img.tex && img.used === ps_.encN) flushEnc();
    img.gen++;
    const level = h[a + 1], rawLayer = h[a + 2], ownBack = (rawLayer & 0x10000) !== 0, layer = rawLayer & 0xffff;
    const x = h[a + 3], y = h[a + 4];
    if (level >= img.levels) return;
    const w = h[a + 5], th = h[a + 6];
    const d = Math.max(1, h[a + 7]), bpr = h[a + 8], p = blob + h[a + 9];
    const rows = (img.bc || img.bcSw) ? Math.ceil(th / 4) : th;
    const byteLen = Math.min(bpr * rows * d, u8.byteLength - p);
    if (ownBack && ownStore) ownStore.putTex(h[a], level, layer, w, th, bpr, u8, p, byteLen);
    uploadTexBytes(img, level, layer, x, y, w, th, d, bpr, u8, p, byteLen);
  }
  function ownIndex(h, a) {
    const kind = h[a + 3];
    if (kind === 2) ownStore.clear();
    else if (kind === 3) { Atomics.store(M.HEAP32, h[a + 2] >>> 2, ownStore.adopt(h[a]) ? 1 : 2); }
    else if (kind === 4) ownStore.mark(h[a]);
  }
  function ownRestore(h, a) {
    if (!ownStore) return;
    const id = h[a], level = h[a + 1], layer = h[a + 2], kind = h[a + 3];
    if (kind >= 2) { ownIndex(h, a); return; }
    if (kind === 1) {
      const b = bufsA[id];
      if (!b) return;
      ownStore.restoreBuf(id, (src, len) => {
        const n = (len + 3) & ~3;
        if (n === len) device.queue.writeBuffer(b.buf, 0, src, 0, len);
        else { const pad = new Uint8Array(n); pad.set(src); device.queue.writeBuffer(b.buf, 0, pad, 0, n); }
      });
    } else {
      const img = res.get(id);
      if (!img || (!img.tex && !img.pending) || level >= img.levels) return;
      ownStore.restoreTex(id, level, layer, (src, w, th, bpr, len) => {
        uploadTexBytes(img, level, layer, 0, 0, w, th, 1, bpr, src, 0, len);
      });
    }
  }

  let lastBlit = null;
  function blit(h, f32, a) {
    const sId = h[a], dId = h[a + 6];
    const s = resA[sId], d = resA[dId];
    if (s?.pending) finishPending(s, true);
    if (d?.pending) finishPending(d, true);
    if (!s || !d || !s.tex || !d.tex) return;
    const sl = h[a + 1], dl = h[a + 7];
    const sx0 = h[a + 2], sy0 = h[a + 3], sx1 = h[a + 4], sy1 = h[a + 5], dx0 = h[a + 8], dy0 = h[a + 9], dx1 = h[a + 10], dy1 = h[a + 11], filt = h[a + 12];
    // Duplicate Blit Elision: skip back-to-back identical StretchRects when neither src nor dst changed (saves 1 full 1080p->540p pass/f).
    if (lastBlit && !s.clear.size && !d.clear.size &&
        lastBlit.s === s && lastBlit.d === d && lastBlit.sGen === s.gen && lastBlit.dGen === d.gen &&
        lastBlit.sl === sl && lastBlit.dl === dl && lastBlit.sx0 === sx0 && lastBlit.sy0 === sy0 &&
        lastBlit.sx1 === sx1 && lastBlit.sy1 === sy1 && lastBlit.dx0 === dx0 && lastBlit.dy0 === dy0 &&
        lastBlit.dx1 === dx1 && lastBlit.dy1 === dy1 && lastBlit.filt === filt) {
      cumStats.blitsElided++;
      return;
    }
    settle(s);
    if (s.astcTodo) astcReady(s);
    const fullDst = dx0 === 0 && dy0 === 0 && dx1 >= lvlW(d, dl) && dy1 >= lvlH(d, dl);
    if (fullDst && d.clear.size) {
      if (s.depth) { const z = d.clear.get(0); if (z) { delete z.z; if (z.s === undefined) d.clear.delete(0); } }
      else d.clear.delete(dl);
    } else if (d.clear.size) settle(d);
    endPass();
    s.used = d.used = ps_.encN;
    d.gen++;
    lastBlit = { s, d, sGen: s.gen, dGen: d.gen, sl, dl, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, filt };
    const same = sx1 - sx0 === dx1 - dx0 && sy1 - sy0 === dy1 - dy0;
    if (same && s.fmt === d.fmt && !s.depth && !(s === d && sl === dl)) {
      if (pktSwapBlits.has(a)) {
        // Verify every bind group referencing s or d can be rebuilt (has stageWords & rtTids) before swapping.
        let canDoSwap = true;
        for (const tid of [s.id, d.id]) {
          const ks = texBinds.get(tid);
          if (ks) for (const bid of ks) {
            const be = bindArr[bid];
            if (be && (!be.stageWords || !be.rtTids || !be.rtTids.length)) { canDoSwap = false; break; }
          }
          if (!canDoSwap) break;
        }
        if (canDoSwap) {
          // Zero-copy ping-pong texture rename: s's old contents are provably overwritten before any read after this blit.
          const swapF = ['tex', 'tv0', 'tv0s', 'sv0', 'sv1', 'sv0c', 'sv1c', 'views', 'blitBinds', 'screenBind'];
          for (let k = 0; k < swapF.length; k++) { const f = swapF[k], tmp = s[f]; s[f] = d[f]; d[f] = tmp; }
          s.gen++;
          const seenB = new Set();
          for (const tid of [s.id, d.id]) {
            const ks = texBinds.get(tid);
            if (ks) for (const bid of ks) {
              if (seenB.has(bid)) continue;
              seenB.add(bid);
              const be = bindArr[bid];
              if (!be) continue;
              // Key strictly by the ordered tuple of current GPUTextures for be.rtTids (never by blit (s.tex, d.tex),
              // which collides on reverse-direction A<->B or 3-way swaps and binds the render target as a texture!).
              const rtIds = be.rtTids;
              if (!be.swapCache) be.swapCache = new Map();
              let m = be.swapCache;
              for (let k = 0; k < rtIds.length - 1; k++) {
                const tk = resA[rtIds[k]]?.tex || null;
                let nxt = m.get(tk);
                if (!nxt) m.set(tk, nxt = new Map());
                m = nxt;
              }
              const lastTex = resA[rtIds[rtIds.length - 1]]?.tex || null;
              let cached = m.get(lastTex);
              if (!cached) {
                cached = buildBindGroupForLayout(be.stageMask, be.stageWords, be.layoutK, 0, null);
                m.set(lastTex, cached);
              }
              if (be.bg !== cached) {
                evictBundlesFor(be.uid);
                if (be.byBgl) {
                  for (const av of be.byBgl.values()) evictBundlesFor(av.uid);
                  be.byBgl.clear();
                }
                if (be.ringVariants) {
                  for (const rv of be.ringVariants.values()) {
                    evictBundlesFor(rv.uid);
                    if (rv.byBgl) { for (const av of rv.byBgl.values()) evictBundlesFor(av.uid); rv.byBgl.clear(); }
                  }
                  be.ringVariants = null;
                }
                be.bg = cached;
                be.uid = nextUid++;
                be.evicted = false;
                if (ps_.curBind === be) ps_.curBind = null;
              }
            }
          }
          cumStats.blitsSwapped = (cumStats.blitsSwapped || 0) + 1;
          return;
        }
      }
      enc().copyTextureToTexture({ texture: s.tex, mipLevel: sl & 255, origin: [sx0, sy0, sl >>> 8] },
        { texture: d.tex, mipLevel: dl & 255, origin: [dx0, dy0, dl >>> 8] }, [sx1 - sx0, sy1 - sy0, 1]);
      return;
    }
    if (s === d) { note('selfblit', 'StretchRect within one surface skipped'); return; }
    const unf = FLOAT32.has(s.fmt) && !has('float32-filterable');
    const sw = lvlW(s, sl), sh = lvlH(s, sl);
    // Fullscreen triangle uses q = (0,0), (2,0), (0,2), so q = (1,1) at the bottom-right of the viewport.
    const off = ringSlot5(sx0 / sw, sy0 / sh, (sx1 - sx0) / sw, (sy1 - sy0) / sh, 0);
    const zPend = s.depth && d.clear.size ? d.clear.get(0) : undefined;
    const pass = enc().beginRenderPass(s.depth
      ? { colorAttachments: [], depthStencilAttachment: { view: targetView(d, 0, 0),
          depthLoadOp: fullDst ? 'clear' : 'load', depthClearValue: 1, depthStoreOp: 'store',
          stencilLoadOp: zPend && zPend.s !== undefined ? 'clear' : 'load', stencilClearValue: zPend?.s ?? 0, stencilStoreOp: 'store' } }
      : { colorAttachments: [{ view: targetView(d, dl, 0), loadOp: fullDst ? 'clear' : 'load', storeOp: 'store' }] });
    if (s.depth && zPend) d.clear.delete(0);
    pk.passes++;
    pass.setPipeline(blitPipe(d.fmt, s.depth, unf));
    pass.setBindGroup(0, ringBind, [off]);
    const smpLin = !(unf || h[a + 12] < 2);
    const bk = (sl << 2) | (unf ? 2 : 0) | (smpLin ? 1 : 0);
    let bg = s.blitBinds?.get(bk);
    if (!bg) {
      const srcView = s.depth ? (unf ? dummy.u2d : dummy['2d']) : targetView(s, sl, 0);
      bg = device.createBindGroup({ layout: unf ? blitBglU : blitBgl, entries: [
        { binding: 0, resource: smpLin ? linear : nearest }, { binding: 1, resource: srcView },
        { binding: 2, resource: s.depth ? sampleView(s, 0, 0) : dummy.depth }] });
      (s.blitBinds ||= new Map()).set(bk, bg);
    }
    pass.setBindGroup(1, bg);
    pass.setViewport(dx0, dy0, dx1 - dx0, dy1 - dy0, 0, 1);
    pass.setScissorRect(dx0, dy0, dx1 - dx0, dy1 - dy0);
    pass.draw(3);
    pass.end();
  }

  // The rows reach the guest when the GPU has drawn them; the game thread waits on box.reads.
  function read(h, a) {
    const id = h[a], img = res.get(id), level = h[a + 1], layer = h[a + 2], w = h[a + 3], th = h[a + 4], pitch = h[a + 5], dst = h[a + 6];
    const bump = () => { if (lost) return; Atomics.add(M.HEAP32, box + B_READS, 1); ringNotify(M.HEAP32, box, B_READS); };
    const vb = bufsA[id];
    if (vb) {                                             // host/d3d9.c own_ask: whole buffer, w = byte offset, th = bytes
      views();
      if (ownStore && ownStore.readBuf(id, w, th, M.HEAPU8, dst)) { pk.reads++; bump(); return; }
      endPass(); pk.reads++;
      const buf = device.createBuffer({ size: th, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
      enc().copyBufferToBuffer(vb.buf, w, buf, 0, th); flushEnc(); readsInFlight++;
      onLoss.wait(buf.mapAsync(GPUMapMode.READ).then(() => true, e => { if (!lost) report('STOP gpu.js: buffer read failed: ' + e.message); return false; }))
        .then(ok => { if (ok && !lost) { views(); M.HEAPU8.set(new Uint8Array(buf.getMappedRange()), dst); } })
        .finally(() => { readsInFlight--; try { buf.destroy(); } catch {} bump(); });
      return;
    }
    if (ownStore && img) { views(); if (ownStore.readTex(id, level, layer, th, pitch, M.HEAPU8, dst)) { pk.reads++; bump(); return; } }
    if (img?.pending) finishPending(img, true);
    if (img && img.tex && img.bc) {
      settle(img); endPass(); pk.reads++;
      const n = img.bpt * (w + 3 >> 2), rows = th + 3 >> 2, br = n + 255 & ~255;
      const buf = device.createBuffer({ size: br * rows, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
      enc().copyTextureToBuffer({ texture: img.tex, mipLevel: level, origin: [0, 0, layer] }, { buffer: buf, bytesPerRow: br }, [w, th, 1]);
      flushEnc(); readsInFlight++;
      onLoss.wait(buf.mapAsync(GPUMapMode.READ).then(() => true, e => { if (!lost) report('STOP gpu.js: BC read failed: ' + e.message); return false; }))
        .then(ok => { if (ok && !lost) { const src = new Uint8Array(buf.getMappedRange()); views(); for (let r = 0; r < rows; r++) M.HEAPU8.set(src.subarray(r * br, r * br + n), dst + r * pitch); } })
        .finally(() => { readsInFlight--; try { buf.destroy(); } catch {} bump(); });
      return;
    }
    if (!img || !img.tex || img.depth || img.bc) { note('read', `readback of ${img ? img.fmt : 'unknown'} image not supported`); bump(); return; }
    settle(img);
    endPass();
    pk.reads++;
    const row = (img.bpt * w + 255) & ~255;
    const buf = device.createBuffer({ size: row * th, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
    enc().copyTextureToBuffer({ texture: img.tex, mipLevel: level, origin: [0, 0, layer] }, { buffer: buf, bytesPerRow: row }, [w, th, 1]);
    flushEnc();
    readsInFlight++;
    onLoss.wait(buf.mapAsync(GPUMapMode.READ).then(() => true, e => { if (!lost) report('STOP gpu.js: read failed: ' + e.message); return false; }))
      .then(ok => {
        if (!ok || lost) return;
        const src = new Uint8Array(buf.getMappedRange()), n = img.bpt * w;
        if (img.swz) for (let i = 0; i < src.length; i += 4) { const t = src[i]; src[i] = src[i + 2]; src[i + 2] = t; }
        views();
        if (dst + pitch * (th - 1) + n > M.HEAPU8.length) { note('readptr', 'read pointer outside the heap'); return; }
        for (let r = 0; r < th; r++) M.HEAPU8.set(src.subarray(r * row, r * row + n), dst + r * pitch);
      }).finally(() => { readsInFlight--; try { buf.destroy(); } catch {} bump(); });
  }

  function free(id) {
    const img = res.get(id);
    if (img) {
      if (img.used === ps_.encN || img === ps_.rt || img === ps_.ds) flushEnc();
      if (img.pending) finishPending(img, false);
      if (img.tex) { kill(img.tex); destroyedTextures++; vramAccountSub(img.vramBytes); }
      if (img.ring) {
        for (const r of img.ring) if (r && r.tex && r.tex !== img.tex) { kill(r.tex); destroyedTextures++; vramAccountSub(img.vramBytes); }
        img.ring = null;
      }
      img.gen++;
      if (lastBlit && (lastBlit.s === img || lastBlit.d === img)) lastBlit = null;
      img.sized?.forEach(d => { kill(d.tex); destroyedTextures++; });
      res.delete(id);
      if (id === rnGfxSsaoId) { rnGfxSsaoId = 0; rnGfxSsaoW = rnGfxSsaoH = 0; }
      if (id === rnGfxSsaoScratchId) rnGfxSsaoScratchId = 0;
    }
    rnGfxCpuMir.delete(id);
    if (rnGfxSnow.built && (id === rnGfxSnow.vbId || id === rnGfxSnow.ibId)) {
      if (rnGfxSnow.cVb) { rnGfxSnow.cVb.buf.destroy(); rnGfxSnow.cVb = null; }
      if (rnGfxSnow.cIb) { rnGfxSnow.cIb.buf.destroy(); rnGfxSnow.cIb = null; }
      bufsA[999901] = undefined; bufsA[999902] = undefined;
      rnGfxSnow.built = false; rnGfxSnow.vbId = rnGfxSnow.ibId = 0; rnGfxSnow.ranges.clear();
    }
    const b = bufsA[id];
    if (b) { if (b.used === ps_.encN || b.preEnc === ps_.encN || b.copiedEnc === ps_.encN) flushEnc(); evictBundlesFor(b.uid); kill(b.buf); destroyedBuffers++; bufs.delete(id); }
    const sh = shaders.get(id);
    if (sh) {
      shaders.delete(id);
      if (byHash.get(sh.hash) === id) byHash.delete(sh.hash);
    }
    const dl = decls.get(id);
    if (dl) {
      decls.delete(id);
      if (byHash.get(dl.hash) === id) byHash.delete(dl.hash);
    }
    const q = qById.get(id);
    if (q) {
      const qi = qOpen.indexOf(q);
      if (qi >= 0) qOpen.splice(qi, 1);
      qById.delete(id);
    }
    dropBinds(id);
  }

  // ---- one packet, in order ----------------------------------------------------------------------------------
  const textDec = new TextDecoder();
  function parseShader(h, u8, a) {
    const n = h[a + 2], m = h[a + 3], p = (a + 22 + n) * 4;
    const isPs = h[a + 1] === 1;
    const text = textDec.decode(u8.slice(p, p + m)), code = shaderText(text, isPs);
    const tags = rnGfxShaderTags(code, isPs);
    const sh = { isPs, mid: MF && globalThis.midRows(text, isPs), isSnow: tags.isSnow, isGamma: tags.isGamma, isSsaoGen: tags.isSsaoGen, isSsaoHBlur: tags.isSsaoHBlur, isSsaoVBlur: tags.isSsaoVBlur, code, inputs: Array.from(h.subarray(a + 4, a + 20)), texMask: h[a + 20] & 0xffff, cubeMask: h[a + 20] >>> 16,
      cmpMask: h[a + 21] & 0xffff, volMask: h[a + 21] >>> 16, mods: new Map(), dtMods: new Map() };
    // Compile shader modules lazily on pipeline creation (never eagerly for unused SDS shaders).
    const hash = shaderHash(isPs, sh.inputs, code);
    sh.hash = hash;
    sh.sem = isPs ? semAnalyzePs(code) : null;
    sh.ndcQuad = !isPs && code.includes('o.pos = (i.v0.xyzx * k0.xxxy + k0.yyyx);') && code.includes('const k0 = vec4f(1, 0, 0, 0);');
    sh.quad2d = !isPs && code.includes('o.pos = vec4f((r0.xz * k0.zz + k0.ww), o.pos.zw);') && code.includes('const k0 = vec4f(1, 256, 2, -1);');
    return sh;
  }
  function parseDecl(h, a) {
    const list = [];
    for (let k = 0; k < h[a + 1]; k++) {
      const w0 = h[a + 2 + 2 * k], w1 = h[a + 3 + 2 * k];
      if ((w0 & 0xffff) === 0xff) break;
      list.push({ stream: w0 & 0xffff, offset: w0 >>> 16, type: w1 & 255, usage: w1 >>> 16 & 255, index: w1 >>> 24 });
    }
    list.hash = objHash(JSON.stringify(list));
    return list;
  }
  // A packet's new pipelines compile in parallel before it runs (sync mode): createRenderPipeline would compile them
  // one after another in the GPU process (~16 ms each with warm stages), createRenderPipelineAsync uses its compile
  // threads. Joins already-in-flight background pre-warm promises (zero duplicate compile) and overlays same-packet
  // GPU_SHADER / GPU_DECL commands so newly-streamed shaders compile in parallel too. Zero draws are ever skipped.
  const pktParsedSh = new Map(), pktParsedDl = new Map();
  function packetPipes(slot) {
    views();
    pktFreshKeys.clear(); pktParsedSh.clear(); pktParsedDl.clear();
    const h = M.HEAPU32, u8 = M.HEAPU8, s = box + B_SLOT + slot * B_SLOTN, end = (h[s] >>> 2) + h[s + 1], waits = [];
    let ovSh = null, ovDl = null;
    const getSh = id => (ovSh && ovSh.has(id)) ? ovSh.get(id) : shaders.get(id);
    const getDl = id => (ovDl && ovDl.has(id)) ? ovDl.get(id) : decls.get(id);
    for (let i = h[s] >>> 2; i < end;) {
      const op = h[i] & 255, a = i + 1;
      i = a + (h[i] >>> 8);
      if (op === GPU_SHADER) {
        const sh = parseShader(h, u8, a);
        pktParsedSh.set(a, sh);
        (ovSh ||= new Map()).set(h[a], sh);
        continue;
      }
      if (op === GPU_DECL) {
        const dl = parseDecl(h, a);
        pktParsedDl.set(a, dl);
        (ovDl ||= new Map()).set(h[a], dl);
        continue;
      }
      if (op === GPU_FREE) {
        if (ovSh || shaders.has(h[a])) (ovSh ||= new Map()).set(h[a], null);
        if (ovDl || decls.has(h[a])) (ovDl ||= new Map()).set(h[a], null);
        continue;
      }
      if (op !== GPU_PIPE) continue;
      const key = pipeKeyWith(h, a, getSh, getDl);
      if (!key) continue;
      const cur = warm.get(key);
      if (cur && cur.p) continue;                 // already compiled before this packet (true 0 ms prehit!)
      if (cur && cur.promise) {                   // join in-flight async pre-warm (no duplicate sync compile!)
        pktFreshKeys.add(key);
        pk.inFlightHits++; cumStats.inFlightHits++;
        waits.push(cur.promise);
        continue;
      }
      if (cur && cur.defer) {                     // already queued/compiling from an earlier packet's definition
        const job = cur.defer;
        if (job.state === 'queued' && deferActive < DEFER_MAX) startDeferJob(job);
        pktFreshKeys.add(key);
        if (cur.promise) waits.push(cur.promise);
        continue;
      }
      // Capture immutable shader/decl objects into a content-addressed CompiledPipe entry in `warm`.
      // Pipeline numeric IDs are never stored here; makePipe attaches pipeArr[id] by content key in command order.
      const wa = a + 4;
      const vsObj = getSh(h[wa + D_VS]), psObj = getSh(h[wa + D_PS]), dlObj = getDl(h[wa + D_DECL]);
      if (!vsObj || !psObj || !dlObj) continue;
      const raw = h.slice(a, a + 4 + D_N);
      const e = { key, p: null, promise: null, meta: null, defer: null, waiters: null, pNoDs: null, noDsPending: false,
        vsObj, psObj, dlObj, raw };
      const job = { key, raw, vsObj, psObj, dlObj, state: 'queued', e };
      e.defer = job;
      warm.set(key, e);
      pktFreshKeys.add(key);
      pk.packetAsync++; cumStats.packetAsync++;
      if (deferActive < DEFER_MAX) startDeferJob(job);
      else deferQ.push(job);
      if (e.promise) waits.push(e.promise);
    }
    return waits;
  }
  // Shadow-Cascade Producer-Consumer Render-Pass Coalescing (Virtual Depth Ring):
  // Detects K>=2 interleaved (CLEAR depth S -> depth-only shadow pass on S -> 1080p resolve pass on (T,D) sampling S),
  // executes all K shadow passes into companion ring slots of S (slot K-1 = S's own texture so S keeps final cascade),
  // then executes all K 1080p resolve passes back-to-back inside ONE single 1080p render pass (eliminating K-1 full 1080p tile load+stores).
  function coalesceShadowCascades(h, f32, i0, end) {
    if (qOpen.length) return -1;
    const a0 = i0 + 1;
    if (h[a0] !== 0 || h[a0 + 2] !== 2) return -1;     // must be depth-only CLEAR (rt=0, flags=2)
    const sId = h[a0 + 1], S = resA[sId];
    if (!S || !S.depth || !S.tex) return -1;
    if (h[a0 + 6] !== 0 || h[a0 + 7] !== 0 || h[a0 + 8] < S.w || h[a0 + 9] < S.h) return -1;
    const episodes = [];
    let cur = i0, tId = -1, dId = -1, tRtl = 0, tSrgb = 0;
    while (cur < end && episodes.length < 8) {
      if ((h[cur] & 255) !== GPU_CLEAR) break;
      const ca = cur + 1, cNext = ca + (h[cur] >>> 8);
      if (h[ca] !== 0 || h[ca + 1] !== sId || h[ca + 2] !== 2) break;
      if (h[ca + 6] !== 0 || h[ca + 7] !== 0 || h[ca + 8] < S.w || h[ca + 9] < S.h) break;
      // Scan 1+ depth-only producer draws writing DS=sId (RT=GF_NONE).
      const prodStart = cNext;
      let p = prodStart, prodCount = 0, ok = true;
      const prodBinds = [];
      while (p < end && (h[p] & 255) === GPU_DRAW) {
        const da = p + 1, dNext = da + (h[p] >>> 8);
        const rtId = h[da + X_RT], dsId = h[da + X_DS];
        const rtObj = rtId ? resA[rtId] : null;
        if (dsId !== sId || (rtObj && rtObj.tex)) break;
        const pe = pipeArr[h[da + X_PIPE]];
        if (!pe || !pe.p) { ok = false; break; }
        const bid = pe.emptyBinds ? 0 : h[da + X_BINDS];
        if (bid) {
          const be = bindArr[bid];
          if (!be) { ok = false; break; }
          prodBinds.push(be);
        }
        prodCount++;
        p = dNext;
      }
      if (!ok || prodCount === 0) break;
      const prodEnd = p;
      // Scan 1+ consumer draws writing a shared color target (tId, dId, tRtl, tSrgb).
      const consStart = p;
      let consCount = 0, epReadsS = false;
      const sBinds = new Set();
      while (p < end && (h[p] & 255) === GPU_DRAW) {
        const da = p + 1, dNext = da + (h[p] >>> 8);
        const rtId = h[da + X_RT], dsId = h[da + X_DS], rtl = h[da + X_RTL], srgb = h[da + X_SRGB];
        if (consCount === 0 && tId < 0) {
          const rtObj = rtId ? resA[rtId] : null;
          if (!rtObj || !rtObj.tex || rtId === sId || dsId === sId) { ok = false; break; }
          tId = rtId; dId = dsId; tRtl = rtl; tSrgb = srgb;
        } else if (rtId !== tId || dsId !== dId || rtl !== tRtl || srgb !== tSrgb) {
          break;
        }
        const pe = pipeArr[h[da + X_PIPE]];
        if (!pe || !pe.p) { ok = false; break; }
        const bid = pe.emptyBinds ? 0 : h[da + X_BINDS];
        if (bid) {
          const be = bindArr[bid];
          if (!be) { ok = false; break; }
          if (be.tids && be.tids.includes(sId)) {
            if (!be.stageWords) { ok = false; break; }
            epReadsS = true;
            sBinds.add(bid);
          }
        }
        consCount++;
        p = dNext;
      }
      if (!ok || consCount === 0 || !epReadsS) break;
      // Verify no producer draw in this episode samples the consumer targets (tId or dId).
      for (let k = 0; k < prodBinds.length; k++) {
        const rts = prodBinds[k].rtTids;
        if (rts && (rts.includes(tId) || (dId && rts.includes(dId)))) { ok = false; break; }
      }
      if (!ok) break;
      episodes.push({ clearA: ca, prodStart, prodEnd, consStart, consEnd: p, sBinds });
      cur = p;
    }
    const K = episodes.length;
    if (K < 2) return -1;
    // Also verify episode 0's producers against final (tId, dId) (already checked above since tId/dId set in ep 0).
    // Phase 1: Execute all K producer cascades (slots 0..K-2 use companion textures; slot K-1 uses S's own texture!).
    endPass();
    const origTex = S.tex, origTv0 = S.tv0, origSv0 = S.sv0, origSv1 = S.sv1, origSv0c = S.sv0c, origSv1c = S.sv1c, origTv0s = S.tv0s;
    for (let e = 0; e < K; e++) {
      const ep = episodes[e];
      if (e < K - 1) {
        const slot = getDepthRingSlot(S, e);
        S.tex = slot.tex; S.tv0 = slot.tv0; S.sv0 = slot.sv0; S.sv1 = S.sv0c = S.sv1c = S.tv0s = null; S.views.clear();
        suppressPassDiscard = true;
      } else {
        S.tex = origTex; S.tv0 = origTv0; S.sv0 = origSv0; S.sv1 = origSv1; S.sv0c = origSv0c; S.sv1c = origSv1c; S.tv0s = origTv0s; S.views.clear();
        suppressPassDiscard = false;
      }
      clear(h, f32, ep.clearA);
      for (let p = ep.prodStart; p < ep.prodEnd; ) {
        const a = p + 1, next = a + (h[p] >>> 8);
        if (useBundle) p = drawRun(h, f32, a, next, ep.prodEnd);
        else { draw(h, f32, a); p = next; }
      }
      endPass();
    }
    suppressPassDiscard = false;
    // Phase 2: Execute all K consumer resolve batches back-to-back inside ONE single render pass on (tId, dId)!
    for (let e = 0; e < K; e++) {
      const ep = episodes[e];
      const saved = [];
      if (e < K - 1) {
        const slot = getDepthRingSlot(S, e);
        for (const bid of ep.sBinds) {
          const origBe = bindArr[bid];
          saved.push([bid, origBe]);
          bindArr[bid] = getBindRingVariant(origBe, sId, slot);
        }
      }
      for (let p = ep.consStart; p < ep.consEnd; ) {
        const a = p + 1, next = a + (h[p] >>> 8);
        if (useBundle) p = drawRun(h, f32, a, next, ep.consEnd);
        else { draw(h, f32, a); p = next; }
      }
      for (let k = 0; k < saved.length; k++) bindArr[saved[k][0]] = saved[k][1];
    }
    cumStats.shadowCoalesceGroups++;
    cumStats.shadowPassesSaved += (K - 1);
    return episodes[K - 1].consEnd;
  }
  let feelCurPkt = null, feelCurPresRec = null;
  function run(slot) {
    sweepModCache(performance.now());
    if (paceHeld) drawHeld();
    playTape();
    views();
    const h = M.HEAPU32, u8 = M.HEAPU8, f32 = M.HEAPF32, s = box + B_SLOT + slot * B_SLOTN;
    const blob = h[s + 8], end = (h[s] >>> 2) + h[s + 1];
    curVtxBase = h[s + 2];
    curIdxBase = h[s + 4];
    curUniBase = h[s + 6];
    curUniEndW = (curUniBase + h[s + 7]) >>> 2;
    const tu = performance.now();
    if (presentMode === 'raf') ackEarly(h, h[s] >>> 2, end);
    const twice = midStep(h, f32, s, end);
    upload(s, twice);
    T.on = twice; T.uv = T.up = T.um = -1;
    pk.upms = performance.now() - tu;
    computePacketDiscards(h, h[s] >>> 2, end);
    rnGfxSnowCompact(h, h[s] >>> 2, end);
    for (let i = h[s] >>> 2; i < end;) {
      const iStart = i;
      const op = h[i] & 255, a = i + 1;
      i = a + (h[i] >>> 8);
      switch (op) {
      case GPU_DRAW:
        // Occlusion answers early: the game issues its ~110 queries right after the depth prepass (draws 572-674 of 1,806,
        // census/oracle/gog/r4_d3d9_gameplay_2frames.tsv) and reads them ~2 ms into the next frame, where GetData blocks until
        // the submit holding them is done. In one submit per Present that was the whole frame (shadows, colour, post). Submit
        // once here, where the game leaves the queries' target anyway: no pass is split, the results are the same.
        if (qN > qResolved && !qOpen.length && (h[a + X_RT] !== ps_.rtId || h[a + X_DS] !== ps_.dsId)) { flushEnc(); cumStats.qSplits++; }
        if (rnGfxGammaSkip(h, f32, a)) break;
        rnGfxSsaoPatchDraw(h, a);
        if (useBundle && !qOpen.length) i = drawRun(h, f32, a, i, end);
        else draw(h, f32, a);
        break;
      case GPU_CLEAR: {
        if (rnGfxSsaoClearSkip(h, a, i, end)) break;
        const nextAfter = coalesceShadowCascades(h, f32, iStart, end);
        if (nextAfter >= 0) i = nextAfter;
        else clear(h, f32, a);
        break;
      }
      case GPU_TEXDATA: texData(h, u8, blob, a); break;
      case GPU_TEXTURE: newImage(h[a], { w: h[a + 1], h: h[a + 2], levels: h[a + 3], gf: h[a + 4], target: h[a + 5] & 1 }); break;
      case GPU_CUBE: newImage(h[a], { w: h[a + 1], h: h[a + 1], levels: h[a + 2], gf: h[a + 3], layers: 6, target: h[a + 4] & 1 }); break;
      case GPU_VOLUME: newImage(h[a], { w: h[a + 1], h: h[a + 2], d: h[a + 3], levels: h[a + 4], gf: h[a + 5], dim: '3d' }); break;
      case GPU_TARGET: newImage(h[a], { w: h[a + 1], h: h[a + 2], gf: h[a + 3], target: 1 }); break;
      case GPU_FREE: if (ownStore) ownStore.freeId(h[a]); ownTexBc.delete(h[a]); free(h[a]); break;
      case GPU_PIPE: makePipe(h, a); break;
      case GPU_BINDS: makeBinds(h[a], h, a); break;
      case GPU_UNPIPE: if (pipeArr[h[a]] !== undefined) { if (pipeArr[h[a]]) evictBundlesFor(pipeArr[h[a]].uid); pipeArr[h[a]] = undefined; livePipes--; } break;
      case GPU_UNBINDS: unbind(h[a]); break;
      case GPU_BUF: {
        free(h[a]);
        const size = h[a + 2] + 3 & ~3, kind = h[a + 1] ? 1 : 0;
        bufs.set(h[a], { buf: newBuf(size, kind), uid: nextUid++, size, kind, used: 0, copiedEnc: 0, preEnc: 0, dyn: 0 });
        break;
      }
      case GPU_BUFDATA: bufData(h, u8, blob, a); break;
      case GPU_SHADER: {
        pk.shaders++;
        const sh = pktParsedSh.get(a) || parseShader(h, u8, a);
        const isPs = sh.isPs;
        shaders.set(h[a], sh);
        dropBinds(h[a]);
        pcArrive(sh.hash, h[a]);
        break;
      }
      case GPU_DECL: {
        const list = pktParsedDl.get(a) || parseDecl(h, a);
        decls.set(h[a], list);
        pcArrive(list.hash, h[a]);
        break;
      }
      case GPU_GAMMA: {
        const r = (blob + h[a]) >>> 1, h16 = new Uint16Array(h.buffer);
        let id = true;
        for (let k = 0; k < 256; k++) for (let c = 0; c < 3; c++) {
          const v = h16[r + 256 * c + k] >>> 8;
          lutData[4 * k + c] = v;
          if (v !== k) id = false;
        }
        gammaId = id;
        device.queue.writeTexture({ texture: lut }, lutData, { bytesPerRow: 1024 }, [256, 1]);
        break;
      }
      case GPU_PRESENT: {
        if (!early) asked.shown++;
        const rt = res.get(h[a]), w = h[a + 1], th = h[a + 2];
        if (!rt) { note('present', 'Present of an unknown target'); if (!early) shown(); early = false; break; }
        settle(rt);
        endPass();
        // Shader-ready gate: a frame that skipped a real burst of parked draws (chapter load / scene cut / first frame)
        // is half-drawn ("layered" pop-in). Hold the previous clean frame (or title card) until lateSkip drains to 0,
        // while allowing a lone minor particle/decal compile during steady driving without flashing the overlay.
        lastFrameDraws = pk.draws;
        if (pcHistory.length && lastFrameDraws < 100 && !pcInFlight) pcPump();
        globalThis.rnRumFrame?.(pk.draws);
        const nowGate = performance.now();
        // One hold per world entry (the first world frame after boot, a loading screen or a menu: under 100 draws), then the
        // picture moves: in play a late pipeline only skips its own draws. Holding in play froze the picture 17 times
        // (424 frames) in a play session of 296 s, and a hold that hit its cap started the next one a frame later.
        if (pk.draws + pk.lateSkip < 100 && !gating) gateArmed = true;
        const needGate = pk.lateSkip > 0 && (firstFrame || gating || (gateArmed && (pk.lateSkip >= 8 || pk.lateSkip * 20 >= Math.max(1, pk.draws))));
        const gateHold = needGate && (!gating || (nowGate - gateStartMs) < GATE_MS);
        if (pk.draws + pk.lateSkip >= 100 && !gateHold) gateArmed = false;
        let releaseGate = false;
        if (gateHold) {
          pk.gate = 1;
          cumStats.gateHeldFrames = (cumStats.gateHeldFrames || 0) + 1;
          if (!gating) {
            gating = true;
            gateStartMs = nowGate;
            notifySettle({ state: 'loading', pending: Math.max(0, critPending + deferQ.length + deferActive + packetCompiling + pending), first: firstFrame });
          }
        } else if (gating) {
          gating = false;
          releaseGate = true;
          cumStats.gateReleases = (cumStats.gateReleases || 0) + 1;
        }
        const feelRec = (feelOn && feelTimelineOn) ? {
          presId: frameNo + 1, frameNo,
          t_recv: feelCurPkt ? feelCurPkt.t_recv : 0,
          t_run0: feelCurPkt ? feelCurPkt.t_run0 : 0,
          t_enc_pres: +feelNow().toFixed(3),
          t_submit: 0, t_gpu_done: 0, t_pace_push: 0, t_shown: 0, t_raf: 0, t_done: 0,
          shownFromRaf: false, dropped: false, paceDue: 0, duesLen: 0, paceWork: 0, pacePhi: 0,
          draws: pk.draws, passes: pk.passes, pipewait: +pk.pipewait.toFixed(2), ms: 0,
        } : null;
        if (feelRec) { feelPushFrame(feelRec); feelCurPresRec = feelRec; }
        const twiceNow = T.on; T.on = false;
        if (presentMode === 'immediate') {
          presentDirect(rt, w, th, false, feelRec, gateHold);
          if (feelRec) feelRec.t_shown = feelRec.t_submit;
          if (releaseGate) notifySettle({ state: 'ready', pending: 0 });
        } else if (presentMode === 'paced') {
          // paceDue is still the slot this frame was released on. The guest sleeps until the next one, so `rt` stays as it is.
          const live = step > period && !jitOn && pacePhi === 0 && !gateHold && !firstFrame && !paceDues.length && performance.now() - vsyncT < 2 * period;
          const at = paceDue + (live ? holdVsyncs(readyQ, period, step) : 0) * period;
          const draw = () => presentDirect(rt, w, th, true, feelRec, gateHold);
          if (at > paceDue && performance.now() < at + 1 && vsyncT < at - period / 2) { flushEnc(); paceHeld = { at, draw }; } else draw();
          if (releaseGate) notifySettle({ state: 'ready', pending: 0 });
          // The next display slot: one period after the last, never behind now - period (a slow frame resets the phase, no burst).
          // Never more than two slots ahead, so a fast-forward (host RN_FFWD_UNTIL_S, no screen wait) cannot bank waiting time.
          const now = performance.now();
          if (paceRel >= pacePres && now - paceRel < 2 * step) {     // equal: released in the Present itself
            const gMs = Math.max(0.5, now - paceRel);
            paceWork += 0.1 * (gMs - paceWork);
            if (jitOn && gMs < 40) {
              jitGuestQ.push(gMs);
              if (jitGuestQ.length > 32) jitGuestQ.shift();
            }
            if (step > period && !jitOn) {
              const rel = paceRel;
              device.queue.onSubmittedWorkDone().then(() => { readyQ.push(performance.now() - rel); if (readyQ.length > 64) readyQ.shift(); }, () => {});
            }
          }
          governPace(now, govDraws + pk.draws >= 100 && !gateHold, now - paceRel);
          if (jitOn) {
            jitLastGuestP90 = jitGuestQ.length >= 8 ? jitQuantile(jitGuestQ, 0.90) : Math.max(5.5, paceWork);
            jitLastGpuP85 = jitGpuQ.length >= 8 ? jitQuantile(jitGpuQ, 0.90) : (opts.aa === '0' ? 6.0 : 16.5);
            const targetLead = Math.max(4.0, Math.min(2 * step - 3.0, jitLastGuestP90 + jitLastGpuP85 + jitMargin));
            if (Math.abs(targetLead - jitLead) > 1.0) {
              jitLead += Math.max(-0.08, Math.min(0.08, targetLead - jitLead));
            }
            const mod = jitLead % period;
            let candPhi = mod < 0.5 ? 0 : (((period - mod) % period + period) % period);
            const estSettle = 1.0 + Math.min(8.0, Math.max(4.5, paceWork));
            const subPhase = (candPhi + estSettle) % period;
            if (candPhi > 0 && (subPhase < 3.5 || subPhase > period - 3.8)) {
              candPhi = (((period - 3.8 - estSettle) % period) + period) % period;
            }
            pacePhi = candPhi;
          } else {
            // step > period (light preset, 30 fps): the guest has the whole step until the slot after its release.
            pacePhi = (opts.pll !== false && paceWork < step * (step > period ? 0.75 : 0.62)) ? 0 : (((period * 0.5 - 0.5 - paceWork) % period) + period) % period;
          }
          let minSlot;
          if (jitCatch) {
            // Floor from the slot, not from the release: a late release must not cost the next slot too.
            minSlot = paceGrid(Math.max(now + 1, paceDue + step - period * 0.5), true);
            if (minSlot !== Math.max(now + 1, paceDue + step - period * 0.5)) {    // on the vsync grid, not free-running
              const tail = period - pacePhi, lead = tail + period * Math.max(0, Math.round((jitLead - tail) / period));
              const late = now + 1 > paceDue + step;
              const slot = jitSlot(now, minSlot, paceDue, period, lead,
                jitGuestQ.length >= 8 ? jitQuantile(jitGuestQ, 0.5) : paceWork, jitGpuQ.length >= 8 ? jitQuantile(jitGpuQ, 0.5) : jitLastGpuP85, step);
              if (slot < minSlot) jitStat.late++; else if (late) jitStat.skipped++; else jitStat.onSlot++;
              minSlot = slot;
            }
          // Without JIT, a step of two vsyncs must not round down to the next vsync (paceDue + period): 30 fps ran at 60.
          } else minSlot = paceGrid(jitOn && paceRel ? Math.max(now + 1, paceRel + step - period * 0.35) : Math.max(now + 1, paceDue + step - (step > period ? period * 0.5 : period)), true);
          paceDue = paceDues.length
            ? paceGrid(Math.min(Math.max(paceDue + step, minSlot), now + 2 * step), false)
            : minSlot;
          // Never release two frames < 2 ms apart: Mafia II's 0x5acae0 divides period / dt -> +Inf -> fistp=0 -> div 0
          // if a late catch-up release on a sub-ms loading frame yields a 0 ms GetTickCount() delta.
          if (paceRel && paceDue < paceRel + 2) paceDue = paceRel + 2;
          paceDues.push(paceDue);
          if (feelRec) {
            feelRec.t_pace_push = +feelNow().toFixed(3);
            feelRec.paceDue = +(paceDue + feelOffset).toFixed(3);
            feelRec.duesLen = paceDues.length;
            feelRec.paceWork = +paceWork.toFixed(3);
            feelRec.pacePhi = +pacePhi.toFixed(3);
            feelPacedFifo.push(feelRec);
          }
          while (paceDues.length > 2) {
            paceDues.shift(); paceRel = now; shown();
            if (feelOn) { const dr = feelPacedFifo.shift(); if (dr) { dr.dropped = true; dr.t_shown = +feelNow().toFixed(3); } }
          }
          paceRun(now, false);
        } else {
          if (gateHold) {
            setGameAspect(w, th);
            shownQ.push({ hold: true, w, h: th, acked: early });
            if (feelRec) feelRafFifo.push(feelRec);
            if (twiceNow) dropTape();
          } else {
            setGameAspect(w, th);
            const q = queueTex(w, th); q.mid = twiceNow; q.second = false; q.acked = early;
            enc().copyTextureToTexture({ texture: rt.tex }, { texture: q.tex }, [w, th]);
            T.due = twiceNow;
            flushEnc();
            if (feelRec) feelRafFifo.push(twiceNow ? { ...feelRec, mid: 1 } : feelRec);
            if (releaseGate) q.ready = true;
            shownQ.push(q);
            if (twiceNow) {
              const x = queueTex(w, th); x.mid = false; x.second = true; x.playing = !gateHold && govDraws + pk.draws >= 100; x.guestMs = performance.now() - relAt; x.acked = false;
              T.rt = rt.tex; T.q = x; T.w = w; T.h = th; shownQ.push(x); if (feelRec) feelRafFifo.push(feelRec);
              midLoad();
            }
          }
          if (gov) {
            const now = performance.now(), rel = relAt;
            const tail = shownQ[shownQ.length - (twiceNow && !gateHold ? 2 : 1)];
            lastPlaying = tail.playing = !gateHold && govDraws + pk.draws >= 100;
            tail.guestMs = now - rel;
            if (gov.cap === 30 && rel && now - rel < 2 * step) device.queue.onSubmittedWorkDone().then(() => { readyQ.push(performance.now() - rel); if (readyQ.length > 64) readyQ.shift(); }, () => {});
            releaseHead();
          }
          early = false;
          // host RN_FFWD_UNTIL_S presents without waiting for the screen: keep the newest frames, count the rest as shown. With
          // the screen wait (host/gpu.c gpu_wait, GPU_QUEUED 2) the queue never holds more than 2, so this never drops a frame.
          while (shownQ.length > 2 && shownQ.reduce((k, q) => k + !q.second, 0) > 2) do {
            retireHead(shownQ.shift());
            if (feelOn) { const dr = feelRafFifo.shift(); if (dr) { dr.dropped = true; dr.t_shown = +feelNow().toFixed(3); } }
          } while (shownQ[0]?.second);
          // A step that missed its first refresh starts the next one now, not when it is shown: the game catches up instead of staying late.
          if (MF && step > 1.5 * period && shownQ.length === 1 + !!twiceNow && !shownQ[0].acked && !gateHold && rafSince >= Math.round(step / period) - (Math.round(step / period) >> 1)) {
            ackStep(shownQ[0]);
          }
        }
        pk.present = 1; frameNo++;
        break;
      }
      case GPU_READ: asked.reads++; read(h, a); break;
      case GPU_BLIT: blit(h, f32, a); break;
      case GPU_QUERY: if (h[a + 1]) asked.queries++; query(h, a); break;
      case GPU_RESTORE:
        rnGfxSsaoId = 0; rnGfxSsaoScratchId = 0; rnGfxSsaoW = rnGfxSsaoH = 0;
        if (rnGfxSnow.built) {
          if (rnGfxSnow.cVb) { rnGfxSnow.cVb.buf.destroy(); rnGfxSnow.cVb = null; }
          if (rnGfxSnow.cIb) { rnGfxSnow.cIb.buf.destroy(); rnGfxSnow.cIb = null; }
          bufsA[999901] = undefined; bufsA[999902] = undefined;
          rnGfxSnow.built = false; rnGfxSnow.vbId = rnGfxSnow.ibId = 0; rnGfxSnow.ranges.clear();
        }
        rnGfxCpuMir.clear();
        break;
      case GPU_OWN_STORE: if (ownStore) ownStore.putBuf(h[a], h[a + 1], u8, blob + h[a + 2]); break;
      case GPU_OWN_RESTORE: ownRestore(h, a); break;
      default: fail(`unknown command ${op}`);
      }
    }
    carryQueries();
    flushEnc();
    finishQueries();
  }

  // ---- the page's / worker's loop --------------------------------------------------------------------------------
  const shared = typeof SharedArrayBuffer !== 'undefined' && M.HEAP32.buffer instanceof SharedArrayBuffer;
  const inWorker = typeof WorkerGlobalScope !== 'undefined' && self instanceof WorkerGlobalScope;
  const canSyncWait = inWorker && shared && typeof Atomics.wait === 'function' && opts.waitMode !== 'async';
  const ch = new MessageChannel(), yields = [];
  ch.port1.onmessage = () => yields.shift()?.();
  const yieldTask = () => new Promise(f => { yields.push(f); ch.port2.postMessage(0); });
  // A 6 ms budget cannot rely on a timer that may fire in 15.625 ms. Before the first picture,
  // check the deadline between GPU tasks instead. The compiler and cancellation still get a turn.
  async function bootPipeWait(all, budget) {
    const end = performance.now() + budget;
    let done = false;
    const deadline = async () => {
      while (!done && performance.now() < end) await yieldTask();
    };
    try { await onAbort.wait(Promise.race([all, deadline()])); }
    finally { done = true; }
  }
  const diagCols = ['t', 'present', 'ms', 'pipewait', 'upms', 'draws', 'passes', 'pipes', 'shaders', 'packetAsync', 'syncFallbacks', 'prewarm', 'modMisses', 'bundleHits', 'bundleBuilds', 'skipped', 'parked', 'lateSkip'];
  const DIAG_CAP = 1200, SPIKE_CAP = 400;
  const diagPkts = new Array(DIAG_CAP), diagSpikes = [];
  let diagHead = 0, diagCount = 0;
  const diagRecord = (p, tNow) => {
    const row = [Math.round(tNow), p.present, +(p.ms.toFixed(2)), +(p.pipewait.toFixed(2)), +(p.upms.toFixed(2)),
      p.draws, p.passes, p.pipes, p.shaders, p.packetAsync, p.syncFallbacks, p.prewarm, p.modMisses, p.bundleHits, p.bundleBuilds, p.skipped, p.parked, p.lateSkip];
    diagPkts[diagHead] = row;
    diagHead = (diagHead + 1) % DIAG_CAP;
    if (diagCount < DIAG_CAP) diagCount++;
    if (p.ms + p.pipewait >= 25) {
      if (diagSpikes.length >= SPIKE_CAP) diagSpikes.shift();
      diagSpikes.push(row);
    }
  };
  const startsRestore = slot => { const h = M.HEAPU32, s = box + B_SLOT + slot * B_SLOTN, i = h[s] >>> 2; return h[s + 1] > 0 && (h[i] & 255) === GPU_RESTORE && h[i + 1] === restoreGen; };
  // Takes a packet made for the lost device without drawing it: queries answer visible, readbacks and Presents complete,
  // and single-owner OPFS writes/reads/frees still apply so host-dropped managed resources survive device loss.
  function drain(done) {
    const h = M.HEAPU32, u8 = M.HEAPU8, s = box + B_SLOT + (done % GPU_SLOTS) * B_SLOTN, blob = h[s + 8], end = (h[s] >>> 2) + h[s + 1];
    for (let i = h[s] >>> 2; i < end;) {
      const op = h[i] & 255, a = i + 1;
      i = a + (h[i] >>> 8);
      if (op === GPU_PRESENT) asked.shown++;
      else if (op === GPU_READ) {
        if (ownStore) {
          const id = h[a], level = h[a + 1], layer = h[a + 2], w = h[a + 3], th = h[a + 4], pitch = h[a + 5], dst = h[a + 6];
          if (!ownStore.readBuf(id, w, th, u8, dst)) ownStore.readTex(id, level, layer, th, pitch, u8, dst);
        }
        asked.reads++;
      } else if (op === GPU_QUERY && h[a + 1]) {
        if (h[a + 1] === 1) writeGuest32(h[a + 2], 1024);
        asked.queries++;
      } else if (op === GPU_TEXTURE) {
        const f = GF[h[a + 4]]; if (f) ownTexBc.set(h[a], !!f[2]);
      } else if (op === GPU_CUBE) {
        const f = GF[h[a + 3]]; if (f) ownTexBc.set(h[a], !!f[2]);
      } else if (op === GPU_VOLUME) {
        const f = GF[h[a + 5]]; if (f) ownTexBc.set(h[a], !!f[2]);
      } else if (op === GPU_FREE) {
        if (ownStore) ownStore.freeId(h[a]);
        ownTexBc.delete(h[a]);
      } else if (op === GPU_OWN_STORE && ownStore) {
        ownStore.putBuf(h[a], h[a + 1], u8, blob + h[a + 2]);
      } else if (op === GPU_OWN_RESTORE && ownStore && h[a + 3] >= 2) {
        ownIndex(h, a);
      } else if (op === GPU_TEXDATA && ownStore && (h[a + 2] & 0x10000)) {
        const id = h[a], level = h[a + 1], layer = h[a + 2] & 0xffff, w = h[a + 5], th = h[a + 6], d = Math.max(1, h[a + 7]), bpr = h[a + 8], p = blob + h[a + 9];
        const rows = ownTexBc.get(id) ? Math.ceil(th / 4) : th;
        const byteLen = Math.min(bpr * rows * d, u8.byteLength - p);
        ownStore.putTex(id, level, layer, w, th, bpr, u8, p, byteLen);
      }
    }
    Atomics.store(M.HEAP32, box + B_DONE, done + 1); ringNotify(M.HEAP32, box, B_DONE);
    postAnswered();
  }
  async function pump() {
    let task = performance.now();
    let seq = Atomics.load(M.HEAP32, box + B_DONE);   // last seq read: the publisher's line is not touched while behind it
    for (;;) {
      if (stopped) return;
      views();
      const h = M.HEAP32, done = Atomics.load(h, box + B_DONE);
      if (seq === done) seq = Atomics.load(h, box + B_SEQ);
      if (lost) return;
      if (restoreGen && done !== seq) {
        if (!startsRestore(done % GPU_SLOTS)) { drain(done); continue; }
        restoreGen = 0;
      }
      if (done !== seq) {
        const pktRecv = feelOn ? +feelNow().toFixed(3) : 0;
        if (pipeMode === 'sync') {
          const waits = packetPipes(done % GPU_SLOTS);
          if (waits.length) {
            packetCompiling++;
            const tw = performance.now();
            try {
              const all = Promise.all(waits);
              if (PIPE_BUDGET === Infinity) await onAbort.wait(all);
              else if (firstFrame && PIPE_BUDGET > 0 && PIPE_BUDGET < 16) await bootPipeWait(all, PIPE_BUDGET);
              else { let tm; await onAbort.wait(Promise.race([all, new Promise(f => { tm = setTimeout(f, PIPE_BUDGET); })])); clearTimeout(tm); }
            } finally { packetCompiling--; }
            if (lost || stopped) return;          // the packet stays in the ring for the next device
            pk.pipewait = performance.now() - tw;
            task = performance.now();
            pcPump();
          }
        }
        const t0 = performance.now();
        if (feelOn) { feelCurPkt = { t_recv: pktRecv, t_run0: +(t0 + feelOffset).toFixed(3) }; feelCurPresRec = null; }
        run(done % GPU_SLOTS);
        pktFreshKeys.clear(); pktParsedSh.clear(); pktParsedDl.clear();
        const wasPresent = pk.present;
        const tEnd = performance.now();
        pk.ms = tEnd - t0;
        pk.pending = pending;
        diagRecord(pk, tEnd);
        if (opts.onRawPacket) await opts.onRawPacket(M.HEAPU8, M.HEAPU32, box + B_SLOT + (done % GPU_SLOTS) * B_SLOTN, wasPresent, done);
        Atomics.store(M.HEAP32, box + B_DONE, done + 1);
        ringNotify(M.HEAP32, box, B_DONE);
        if (feelCurPresRec) {
          feelCurPresRec.ms = +(tEnd - t0).toFixed(3);
          feelCurPresRec.t_done = +feelNow().toFixed(3);
          feelCurPresRec = null;
        }
        feelCurPkt = null;
        globalThis.RN_GPU_STATS = { ...pk };
        globalThis.RN_GPU_ONPACKET?.(pk);
        pumpDefer(1);
        govDraws = wasPresent ? 0 : govDraws + pk.draws;
        for (const k in pk) pk[k] = 0;
        if (inWorker) {
          // Dedicated worker never blocks UI input: only yield at frame boundaries (or >12 ms) so rAF/mapAsync/onmessage run.
          if (wasPresent || performance.now() - task > 12) { await yieldTask(); task = performance.now(); }
        } else if (performance.now() - task > 8) {
          await yieldTask(); task = performance.now();
        }
        continue;
      }
      if (ownStore?.drain()) { await yieldTask(); task = performance.now(); continue; }
      // Deferred new-pipeline builds run one per idle turn so a chapter's shader burst never blocks one frame loop.
      if (deferQ.length && deferActive < DEFER_MAX) {
        pumpDefer(1);
        await yieldTask();
        task = performance.now();
        continue;
      }
      // Idle: in a dedicated worker with no async GPU callbacks/rAF queued, block directly on the shared futex (microsecond wakeup).
      const asyncBusy = qInFlight > 0 || readsInFlight > 0 || shownQ.length > 0 || paceDues.length > 0 || pcInFlight > 0 || pending > 0 ||
        deferActive > 0 || deferQ.length > 0;
      if (canSyncWait && (!asyncBusy || opts.waitMode === 'sync')) {
        if (ringSpin(h, box, seq)) continue;
        const w = ringWait(h, box, seq, asyncBusy ? 2 : 16);
        if (w === 'timed-out') { await yieldTask(); task = performance.now(); }
        continue;
      }
      if (shared && Atomics.waitAsync) {
        if (await ringWaitAsync(h, box, seq, onAbort)) task = performance.now();
        continue;
      }
      if (canSyncWait) {
        ringWait(h, box, seq, 1);
        await yieldTask(); task = performance.now();
        continue;
      }
      await onAbort.wait(new Promise(ok => setTimeout(ok, 2))); task = performance.now();
    }
  }
  const stop = () => {
    stopped = true;
    onAbort.cancel();
    flushPipeCache();
    if (pcTimer) { clearTimeout(pcTimer); pcTimer = 0; }
    if (rafTimer) { clearInterval(rafTimer); rafTimer = 0; }
    if (paceTimer) { clearTimeout(paceTimer); paceTimer = 0; }
    paceRafOn = false; paceHeld = null;
    try { views(); Atomics.notify(M.HEAP32, box + B_SEQ); } catch {}
  };
  let ended;
  if (lost) {
    stop();
    if (opts.restore) throw new Error('webgpu: device lost during recovery');
    ended = Promise.resolve();
  } else {
    pumping = true;
    if (opts.restore) { restoreGen = Atomics.add(M.HEAP32, box + B_GEN, 1) + 1 >>> 0; }   // from here this device takes the packets
    ended = pump().catch(e => {
      const h = M.HEAP32, seq = Atomics.load(h, box + B_SEQ), done = Atomics.load(h, box + B_DONE);
      if (done !== seq) { Atomics.store(h, box + B_DONE, seq); ringNotify(h, box, B_DONE); }
      report('STOP ' + (e?.message || e) + '\n' + (e?.stack || ''));
    });
  }
  const cacheStats = () => {
    let texBindsRefs = 0;
    for (const ks of texBinds.values()) texBindsRefs += ks.size;
    return {
      ...cumStats, bundleEnabled: useBundle, bundleCacheSize: bundleCache.size,
      warmSize: warm.size, modCacheSize: modCache.size, cachedPipes: pcKnown.size, cachedShaders: pcKnownS.size, cachedDecls: pcKnownD.size,
      liveTextures: res.size, liveBuffers: bufs.size, liveShaders: shaders.size, liveDecls: decls.size,
      livePipes, liveBinds, texBindsKeys: texBinds.size, texBindsRefs,
      texBglsSize: texBgls.size, layoutsSize: layouts.size + dtLayouts.size, canonicalTexBgl,
      poolBuffers: pool.length, poolBytes, qByIdSize: qById.size, qOpenLen: qOpen.length, samplersSize: samplers.size,
      createdTextures, destroyedTextures, createdBuffers, destroyedBuffers, errors, acct,
      syncPipes, pipeLog: pipeLog.slice(-1500), helpers: helper ? helper.length : helper,
      pcQueueLen: pcQueue.length, pcRestLen: pcRest.length, pcInFlight, pcCpuHot,
      deferQueueLen: deferQ.length, deferActive, deferMax: DEFER_MAX, compileMs: Math.round(compileMs), scene: pcScene, gateHeldFrames: cumStats.gateHeldFrames || 0, gateReleases: cumStats.gateReleases || 0,
      own: ownStore ? ownStore.stats() : null,
    };
  };
  const diagDump = () => {
    const packets = new Array(diagCount);
    const start = diagCount < DIAG_CAP ? 0 : diagHead;
    for (let i = 0; i < diagCount; i++) packets[i] = diagPkts[(start + i) % DIAG_CAP];
    return {
      adapter: `${adapter.info?.vendor || '?'} ${adapter.info?.architecture || ''}`.trim(),
      features: requiredFeatures, presentMode, pipeMode, pipeBudget: PIPE_BUDGET, pll: opts.pll !== false, judder: { ...paceJudder }, govern: gov && { cap: gov.cap, slot: gov.slot, mid: gov.seen, rest: gov.rest },
      canvasBacking: { w: canvas.width, h: canvas.height },
      cols: diagCols, packets, spikes: diagSpikes.slice(), cacheStats: cacheStats(),
      // by the names the seed knows: a device that runs other shader text has other hashes (compatHash)
      pipeUse: (back => [...pipeUse].map(([k, ms]) => [fnv(k.split('|').map((x, i) => i < 2 ? back.get(x) || x : x).join('|')).toString(36), ms]))(new Map([...compatHash].map(([a, b]) => [b, a]))),   // tools/gpu/seed_rank.mjs orders the seed with these
    };
  };
  const feelControl = arg => {
    if (!feelOn) return null;
    if (arg?.reset) {
      feelFrames.length = 0; feelPixelDiffs.length = 0; feelRafs.length = 0;
      feelPrevSmall = null; feelPrevCenter = null;
      feelJudder0 = { ...paceJudder };
    }
    if (arg && 'capture' in arg) feelCapOn = !!arg.capture;
    if (arg && 'stamp' in arg) feelStampOn = !!arg.stamp;
    if (arg && 'timeline' in arg) feelTimelineOn = !!arg.timeline;
    return { feelOn, feelCapOn, feelStampOn, feelTimelineOn };
  };
  const feelDump = async () => {
    if (!feelOn) return null;
    await feelCapChain;
    const jEnd = { ...paceJudder };
    const jDelta = feelJudder0 ? {
      vsyncs: jEnd.vsyncs - feelJudder0.vsyncs,
      repeats: jEnd.repeats - feelJudder0.repeats,
      drops: jEnd.drops - feelJudder0.drops,
    } : null;
    return {
      feelOffset, presentMode, period,
      judderStart: feelJudder0, judderEnd: jEnd, judderDelta: jDelta,
      jit: jitOn ? { lead: +jitLead.toFixed(3), margin: jitMargin, guestP90: +jitLastGuestP90.toFixed(3), gpuP85: +jitLastGpuP85.toFixed(3), pacePhi: +pacePhi.toFixed(3), ...jitStat } : null,
      frames: feelFrames.slice(), pixelDiffs: feelPixelDiffs.slice(), rafs: feelRafs.slice(),
    };
  };
  return { device, ended, lost: () => lost, errors: () => errors, queries: () => qChain, capture, lastTarget: () => lastQ,
    prewarming: () => pcInFlight + pcQueue.length + deferQ.length + deferActive,
    pipesExport, seedExport, flushPipeCache, cacheStats, diagDump,
    feelControl, feelDump,
    setCanvasSize, setCpuPressure, setScene,
    stop };
}
globalThis.startGpu = startGpu;
