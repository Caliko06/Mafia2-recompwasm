'use strict';
// Standalone WebGL2 ABI-10 renderer for browsers/devices without WebGPU (or ?gpu=webgl2).
// Speaks the exact host/gpu.h ABI-10 GpuBox mailbox protocol (with RN_NOBUNDLE=1 compacted UBOs),
// runs in the OffscreenCanvas GPU worker (web/gpu_worker.js) or on the page thread, and keeps
// web/gpu.js completely untouched for WebGPU players.
//
// Design principles:
// 1. Store top row at GL y=0 in all offscreen textures & FBOs; invert clip Y once in VS and flip once
//    on present to the default canvas framebuffer. Viewport, scissor, gl_FragCoord (vPos), dFdy, and
//    CW->CCW winding (gl_FrontFacing / cullFace) then match D3D9 directly.
// 2. Eliminate frame-blocking shader compiles via KHR_parallel_shader_compile + content-hashed
//    WebGLShader reuse + non-blocking lateSkip/gate + background pipe_seed.json prewarm.
// 3. Eliminate WebGL2 CPU overhead via full GL dirty-state diffing, cached FBOs/samplers, and
//    compact attribute tracking.
(() => {
const GPU_ABI = 10, GPU_SLOTS = 3, GPU_STAGES = 16, GPU_STREAMS = 16, GPU_VC_BYTES = 4096, GPU_PC_BYTES = 3584, GPU_UM_BYTES = 256;
const GPU_TARGET = 1, GPU_CLEAR = 2, GPU_PRESENT = 3, GPU_DRAW = 4, GPU_SHADER = 5, GPU_DECL = 6, GPU_TEXTURE = 7,
  GPU_TEXDATA = 8, GPU_FREE = 9, GPU_GAMMA = 10, GPU_READ = 11, GPU_CUBE = 12, GPU_VOLUME = 13, GPU_BUF = 14,
  GPU_BUFDATA = 15, GPU_BLIT = 16, GPU_QUERY = 17, GPU_PIPE = 18, GPU_BINDS = 19, GPU_UNPIPE = 20, GPU_UNBINDS = 21, GPU_RESTORE = 22,
  GPU_OWN_STORE = 23, GPU_OWN_RESTORE = 24;
const GPU_NODS = 0xffffffff;

const X_PIPE = 0, X_BINDS = 1, X_UV = 2, X_UP = 3, X_UM = 4, X_RT = 5, X_RTL = 6, X_DS = 7, X_SRGB = 8, X_VP = 9, X_SC = 15,
  X_SREF = 19, X_BF = 20, X_COUNT = 21, X_FIRST = 22, X_BASEV = 23, X_NINST = 24, X_IB = 25, X_IFMT = 26, X_IOFF = 27,
  X_SMASK = 28, X_STREAM = 29;

const D_TOPO = 0, D_VS = 5, D_PS = 6, D_DECL = 7,
  D_ZEN = 21, D_ZWRITE = 22, D_ZFUNC = 23, D_CULL = 24, D_BLEND = 25, D_SRCB = 26,
  D_DSTB = 27, D_BOP = 28, D_SEPA = 29, D_SRCBA = 30, D_DSTBA = 31, D_BOPA = 32, D_CWRITE = 34,
  D_STEN = 35, D_SFAIL = 36, D_SZFAIL = 37, D_SPASS = 38, D_SFUNC = 39, D_SMASK = 41, D_SWMASK = 42,
  D_TWOSIDED = 43, D_CSFAIL = 44, D_CSZFAIL = 45, D_CSPASS = 46, D_CSFUNC = 47, D_SBIAS = 49, D_SRGBW = 50,
  D_STREAM = 55, D_TEX = 55 + 16 * 4, D_TEXN = 12, D_N = D_TEX + 16 * 12;
const S_STRIDE = 2, S_STEP = 3;
const T_ID = 0, T_AU = 1, T_AV = 2, T_AW = 3, T_MAG = 4, T_MIN = 5, T_MIP = 6, T_ANISO = 7, T_LODBIAS = 8, T_MAXLEVEL = 9, T_SRGB = 11;

const B_ABI = 0, B_SEQ = 1, B_PRESENTS = 2, B_WWAIT = 3, B_DONE = 32, B_SHOWN = 33, B_READS = 34, B_QUERIES = 35,
  B_RWAIT = 36, B_GEN = 37, B_OWN = 38, B_SLOT = 64, B_SLOTN = 10;

const GF_BGRA8 = 0, GF_BC1 = 1, GF_BC2 = 2, GF_BC3 = 3, GF_RGBA16F = 4, GF_RG16F = 5, GF_R16F = 6,
  GF_RGBA32F = 7, GF_RG32F = 8, GF_R32F = 9, GF_RGB10A2 = 10, GF_RG16 = 11, GF_DEPTH = 12, GF_NONE = 13, GF_RGBA8S = 14;
const GF_BPT = [4, 8, 16, 16, 8, 4, 2, 16, 8, 4, 4, 8, 4, 0, 4];
const GF_BC = [0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
const GF_F32 = [0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 0, 1, 0, 0, 0];

const GPU_SPIN = 64;
function ringNotify(h, box, word) { if (Atomics.load(h, box + B_WWAIT) !== 0) Atomics.notify(h, box + word); }
function ringSpin(h, box, seq) {
  for (let k = 0; k < GPU_SPIN; k++) if (Atomics.load(h, box + B_SEQ) !== seq) return true;
  return false;
}
function ringWait(h, box, seq, ms) {
  Atomics.store(h, box + B_RWAIT, 1);
  const w = Atomics.wait(h, box + B_SEQ, seq, ms);
  Atomics.store(h, box + B_RWAIT, 0);
  return w;
}
function gpuWaitGroup() {
  const pending = new Set();
  let closed = false;
  return {
    wait(op) {
      return new Promise((resolve, reject) => {
        if (closed) resolve(false);
        else pending.add(resolve);
        op.then(v => { pending.delete(resolve); resolve(v); }, e => { pending.delete(resolve); reject(e); });
      });
    },
    cancel() { closed = true; for (const r of pending) r(false); pending.clear(); },
  };
}
async function ringWaitAsync(h, box, seq, cancel) {
  Atomics.store(h, box + B_RWAIT, 1);
  const r = Atomics.waitAsync(h, box + B_SEQ, seq);
  if (r.async) await (cancel ? cancel.wait(r.value) : r.value);
  Atomics.store(h, box + B_RWAIT, 0);
  return r.async;
}

const fnv = (str, h = 0x811c9dc5) => { for (let i = 0; i < str.length; i++) h = Math.imul(h ^ str.charCodeAt(i), 0x01000193); return h >>> 0; };
const objHash = str => fnv(str).toString(36) + '.' + fnv(str, 0x9e3779b9).toString(36) + '.' + str.length.toString(36);
const popc = x => { x -= x >>> 1 & 0x55555555; x = (x & 0x33333333) + (x >>> 2 & 0x33333333); return ((x + (x >>> 4) & 0x0f0f0f0f) * 0x01010101) >>> 24; };
const IS_WEBKIT = typeof navigator !== 'undefined' && /AppleWebKit/.test(navigator.userAgent) && !/Chrome|Chromium/.test(navigator.userAgent);

// ---- Shader transforms (lockstep with host/d3d9.c RN_NOBUNDLE=1 sm3_parse_cmap & web/gpu.js) ----------------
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
  if (rel) return { code, count: isPs ? 224 : 256, rel: true };
  const map = new Int16Array(256).fill(-1);
  let count = 0;
  for (let i = 0; i < 256; i++) if (used[i]) map[i] = count++;
  if (count === 0) return { code, count: 0, rel: false };
  code = isPs
    ? code.replace(/struct UP \{ pc: array<vec4f, \d+> \};/, `struct UP { pc: array<vec4f, ${count}> };`)
    : code.replace(/struct UC \{ c: array<vec4f, \d+> \};/, `struct UC { c: array<vec4f, ${count}> };`);
  return { code: code.replace(re, (_, idx) => `${prefix}${map[+idx]}]`), count, rel: false };
}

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
  if (![...pairs.values()].some(t => t.n > 4)) return code;
  out += code.slice(last);
  let decls = '';
  for (const t of pairs.values()) {
    if (t.n <= 4) out = out.replaceAll(`_pcfk${t.id}(`, '(');
    else decls += `var<private> _pcfs${t.id}: f32;\nfn _pcfk${t.id}(v: f32) -> f32 { _pcfs${t.id} += v; return v; }\n`;
  }
  return out.replace('@fragment fn main', decls + '@fragment fn main');
}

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

function semEvalUniformDiscard(ud, f32, uniBase, upOff) {
  if (!ud || upOff === 0xffffffff) return false;
  const val = f32[((uniBase + upOff) >>> 2) + (ud.reg << 2) + ud.comp];
  return ud.op === 'gt' ? (val > ud.thresh) : (val < ud.thresh);
}

// ---- Exact WGSL (host/sm3.c output) -> GLSL ES 3.00 translator ----------------------------------------------
const VO_NAMES = ['t0', 't1', 't2', 't3', 't4', 't5', 't6', 't7', 't8', 't9', 'c0', 'c1', 'cp0', 'cp1', 'fog'];
const VO_TYPES = ['vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec4', 'vec2', 'float'];
const VO_CLIP_MASK = (1 << 12) | (1 << 13);

function computeVoMask(code, isPs) {
  const bi = code.indexOf(isPs ? '@fragment' : '@vertex');
  const body = bi >= 0 ? code.slice(bi) : code;
  const pfx = isPs ? 'i' : 'o';
  let mask = 0;
  for (let k = 0; k < VO_NAMES.length; k++) {
    if (!isPs && (k === 12 || k === 13 || k === 14)) continue; // cp0/cp1/fog handled separately for VS
    if (new RegExp(`\\b${pfx}\\.${VO_NAMES[k]}\\b`).test(body)) mask |= (1 << k);
  }
  if (!isPs && /\bo\.fog\s*=/.test(body.replace('o.fog = 1.0;', ''))) mask |= (1 << 14);
  if (isPs) {
    if (/\bi\.cp0\b/.test(body)) mask |= (1 << 12);
    if (/\bi\.cp1\b/.test(body)) mask |= (1 << 13);
    if (/\bi\.fog\b/.test(body)) mask |= (1 << 14);
  }
  return mask;
}

// Balanced-paren splitter for WGSL `select(a, b, cond)` and `any(lhs < rhs)` vector comparisons.
const GL_CMP_FN = { '>=': 'greaterThanEqual', '<=': 'lessThanEqual', '<': 'lessThan', '>': 'greaterThan', '==': 'equal', '!=': 'notEqual' };
function findTopCmp(expr) {
  let d = 0;
  for (let i = 0; i < expr.length; i++) {
    const ch = expr[i];
    if (ch === '(' || ch === '[') d++;
    else if (ch === ')' || ch === ']') d--;
    else if (d === 0) {
      if ((ch === '&' && expr[i + 1] === '&') || (ch === '|' && expr[i + 1] === '|')) return null;
      const two = expr.slice(i, i + 2);
      if (two === '>=' || two === '<=' || two === '==' || two === '!=') return { op: two, i, len: 2 };
      if (ch === '<' || ch === '>') return { op: ch, i, len: 1 };
    }
  }
  return null;
}

function splitCallArgs(s, start) {
  let d = 1, i = start, argStart = start;
  const args = [];
  for (; i < s.length && d > 0; i++) {
    const ch = s[i];
    if (ch === '(') d++;
    else if (ch === ')') { if (--d === 0) { args.push(s.slice(argStart, i).trim()); return { args, end: i + 1 }; } }
    else if (ch === ',' && d === 1) { args.push(s.slice(argStart, i).trim()); argStart = i + 1; }
  }
  return null;
}

function rewriteWgslCalls(code) {
  let out = '', pos = 0;
  const re = /\b(select|any|textureSampleCompareLevel|textureSampleCompare)\(/g;
  let m;
  while ((m = re.exec(code))) {
    if (m.index < pos) continue;
    const sp = splitCallArgs(code, m.index + m[0].length);
    if (!sp) continue;
    out += code.slice(pos, m.index);
    const fn = m[1];
    if (fn === 'textureSampleCompare' || fn === 'textureSampleCompareLevel') {
      if (sp.args.length === 4) {
        const tex = sp.args[0], uv = rewriteWgslCalls(sp.args[2]), ref = rewriteWgslCalls(sp.args[3]);
        out += `texture(${tex},vec3(${uv},${ref}))`;
      } else {
        out += fn + '(' + sp.args.map(rewriteWgslCalls).join(',') + ')';
      }
    } else if (fn === 'any' && sp.args.length === 1) {
      const arg = rewriteWgslCalls(sp.args[0]);
      const cmp = findTopCmp(arg);
      if (cmp) {
        const lhs = arg.slice(0, cmp.i).trim(), rhs = arg.slice(cmp.i + cmp.len).trim();
        out += `any(${GL_CMP_FN[cmp.op]}(${lhs},${rhs}))`;
      } else {
        out += `any(${arg})`;
      }
    } else if (fn === 'select' && sp.args.length === 3) {
      const a = rewriteWgslCalls(sp.args[0]), b = rewriteWgslCalls(sp.args[1]), c = rewriteWgslCalls(sp.args[2]);
      const cmp = findTopCmp(c);
      if (cmp) {
        const lhs = c.slice(0, cmp.i).trim(), rhs = c.slice(cmp.i + cmp.len).trim();
        const isVec = /^vec[234]\(/.test(a) || /^vec[234]\(/.test(b) || /^vec[234]\(/.test(rhs);
        if (isVec) out += `select(${a},${b},${GL_CMP_FN[cmp.op]}(${lhs},${rhs}))`;
        else out += `select(${a},${b},${c})`;
      } else {
        out += `select(${a},${b},${c})`;
      }
    } else {
      out += fn + '(' + sp.args.map(rewriteWgslCalls).join(',') + ')';
    }
    pos = re.lastIndex = sp.end;
  }
  return out + code.slice(pos);
}

const GL_TYPES = { vec2f: 'vec2', vec3f: 'vec3', vec4f: 'vec4', vec2i: 'ivec2', vec3i: 'ivec3', vec4i: 'ivec4', vec2u: 'uvec2', vec3u: 'uvec3', vec4u: 'uvec4', f32: 'float', i32: 'int', u32: 'uint', bool: 'bool' };
const EMPTY_PS_GLSL = '#version 300 es\nprecision highp float;\nvoid main(){}\n';

// Translate host/sm3.c WGSL to clean GLSL ES 3.00.
// vsOutMask: bitmask of VO fields to emit as VS outs (or 0 for posOnly VS); psInMask: VO fields read by PS.
function wgslToGlsl(sh, attrs, voMask, posOnly) {
  const isPs = sh.isPs;
  if (isPs && posOnly) return EMPTY_PS_GLSL;
  let wgsl = sh.code;
  const uCount = sh.uCount || 1;
  let header = '#version 300 es\nprecision highp float;\nprecision highp int;\n' +
    'layout(std140) uniform Misc { vec4 hp; vec4 fogc; uvec4 af; vec4 ar; vec4 cp[6]; } um;\n' +
    'float select(float a,float b,bool c){return c?b:a;}\n' +
    'vec2 select(vec2 a,vec2 b,bool c){return c?b:a;}\n' +
    'vec3 select(vec3 a,vec3 b,bool c){return c?b:a;}\n' +
    'vec4 select(vec4 a,vec4 b,bool c){return c?b:a;}\n' +
    'vec2 select(vec2 a,vec2 b,bvec2 c){return mix(a,b,c);}\n' +
    'vec3 select(vec3 a,vec3 b,bvec3 c){return mix(a,b,c);}\n' +
    'vec4 select(vec4 a,vec4 b,bvec4 c){return mix(a,b,c);}\n';
  let init = '';
  const wantClip = !isPs && !posOnly && (voMask & VO_CLIP_MASK) !== 0;
  for (let k = 0; k < VO_NAMES.length; k++) {
    if (posOnly) break;
    if (!(voMask & (1 << k))) continue;
    const nm = VO_NAMES[k], ty = VO_TYPES[k];
    header += (isPs ? 'in ' : 'out ') + ty + ' io_' + nm + ';\n';
    if (!isPs) init += 'io_' + nm + '=' + (nm === 'fog' ? '1.0' : ty + '(0.0)') + ';\n';
  }
  if (isPs) {
    header += 'layout(location=0) out vec4 color;\n';
  } else {
    header += 'invariant gl_Position;\n';
    for (let k = 0; k < 16; k++) {
      if (attrs[k]) header += 'layout(location=' + k + ') in vec4 attr' + k + ';\n';
    }
  }

  let body = wgsl;
  if (!isPs) {
    // Strip clip-plane dot products when PS does not use clip planes (or posOnly).
    if (!wantClip) {
      body = body.replace(/\s*if \(um\.af\.w != 0u\) \{[\s\S]*?\} else \{[\s\S]*?\}\n/, '\n');
    }
    // Remove o.fog = 1.0 initialization (handled in `init` if needed, or dropped).
    body = body.replace(/^\s*o\.fog = 1\.0;\n/m, '');
    // Strip or localize VS outputs not in voMask (especially posOnly).
    for (let k = 0; k < VO_NAMES.length; k++) {
      if (!posOnly && (voMask & (1 << k))) continue;
      const fn = VO_NAMES[k], ty = VO_TYPES[k];
      if (!body.includes('o.' + fn)) continue;
      if (fn === 'c0' || fn === 'c1') {
        body = body.replace(new RegExp(`^\\s*o\\.${fn}\\s*=\\s*clamp\\(o\\.${fn},\\s*vec4f\\(0\\.0\\),\\s*vec4f\\(1\\.0\\)\\);\\n`, 'gm'), '');
      }
      const allRefs = body.match(new RegExp(`\\bo\\.${fn}\\b`, 'g'));
      if (!allRefs) continue;
      const lineRe = new RegExp(`^\\s*o\\.${fn}(?:\\.[xyzw]+)?\\s*=[^;\\n]+;\\n`, 'gm');
      const simpleLines = body.match(lineRe);
      if (simpleLines && simpleLines.length === allRefs.length && !new RegExp(`=[^;\\n]*\\bo\\.${fn}\\b`).test(body)) {
        body = body.replace(lineRe, '');
      } else {
        init += `${ty} _d_${fn}=${ty}(0.0);\n`;
        body = body.replace(new RegExp(`\\bo\\.${fn}\\b`, 'g'), `_d_${fn}`);
      }
    }
  }

  body = body
    .replace(/^diagnostic.*|^struct .*|^@group\(0\).*|^@group.* var s\d+:.*$/gm, '')
    .replace(/^@group.* var (x\d+): texture_(\w+).*$/gm, (_, s, t) =>
      'uniform highp sampler' + ({ '2d': '2D', cube: 'Cube', depth_2d: '2DShadow', '3d': '3D' }[t] || '2D') + ' ' + s + ';')
    .replace(/^var<private> (_pcfs\d+): f32;$/gm, 'float $1 = 0.0;')
    .replace(/^@(fragment|vertex) fn main.*$/gm, 'void main(){\n' + init)
    .replace(/var o: VO;/g, 'vec4 pos=vec4(0.0);')
    .replace(/return o;/g, 'gl_Position=vec4(pos.x,-pos.y,2.0*pos.z-pos.w,pos.w);')
    .replace(/return c;/g, 'color=c;')
    .replace(/\bi\.v(\d+)/g, (_, k) => {
      const e = attrs[k];
      if (!e) return 'vec4(0.0,0.0,0.0,1.0)';
      if (e.type === 4) return 'attr' + k + '.bgra';
      if (e.type === 13 || e.type === 14) return 'vec4(attr' + k + '.xyz,1.0)';
      return 'attr' + k;
    })
    .replace(/floor\(i\.pos\.(xy|x|y)\)/g, 'floor(gl_FragCoord.$1)')
    .replace(/\bo\.pos\b/g, 'pos').replace(/\bi\.pos\b/g, 'gl_FragCoord')
    .replace(/\bfront_facing\b/g, 'gl_FrontFacing')
    .replace(/\b[io]\.(t\d+|c\d+|cp\d+|fog)\b/g, 'io_$1')
    .replace(/fn (\w+)\(([^)]*)\) -> (\w+)/g, (_, name, args, t) =>
      GL_TYPES[t] + ' ' + name + '(' + args.replace(/(\w+): (\w+)/g, (_, k, v) => GL_TYPES[v] + ' ' + k) + ')')
    .replace(/switch (\w+) \{/g, 'switch ($1) {')
    .replace(/const (\w+) =/g, 'const vec4 $1 =')
    .replace(/var (rep_\d+): i32/g, 'int $1')
    .replace(/var (fogv|ptsv): f32/g, 'float $1')
    .replace(/var a0/g, 'ivec4 a0')
    .replace(/var (\w+) =/g, 'vec4 $1 =')
    .replace(/let (q\d+) = vec4i/g, 'ivec4 $1 = vec4i')
    .replace(/let (b) = bitcast<u32>/g, 'uint $1 = floatBitsToUint')
    .replace(/let (\w+) =/g, (_, k) => {
      if (k === 'n') return 'vec2 n =';
      if (/^[qmnp]\d+$/.test(k)) return 'vec4 ' + k + ' =';
      if (/^pr\d+$/.test(k)) return 'vec3 ' + k + ' =';
      return 'float ' + k + ' =';
    })
    .replace(/bitcast<f32>\(/g, 'uintBitsToFloat(')
    .replace(/bitcast<u32>\(/g, 'floatBitsToUint(')
    .replace(/textureSampleBias\((x\d+), s\d+, /g, 'texture($1, ')
    .replace(/textureSample(Level)?\((x\d+), s\d+, /g, (_, l, s) => (l ? 'textureLod' : 'texture') + '(' + s + ', ')
    .replace(/textureDimensions/g, 'textureSize')
    .replace(/inverseSqrt/g, 'inversesqrt')
    .replace(/dpdx/g, 'dFdx')
    .replace(/dpdy/g, 'dFdy')
    .replace(/vec4i/g, 'ivec4').replace(/vec3i/g, 'ivec3').replace(/vec2i/g, 'ivec2')
    .replace(/vec4u/g, 'uvec4').replace(/vec3u/g, 'uvec3').replace(/vec2u/g, 'uvec2')
    .replace(/vec([234])f/g, 'vec$1')
    .replace(/\bf32\(/g, 'float(').replace(/\bi32\(/g, 'int(').replace(/\bu32\(/g, 'uint(');

  body = rewriteWgslCalls(body);

  if (body.includes('uc.')) header += `layout(std140) uniform VS { vec4 c[${uCount}]; } uc;\n`;
  if (body.includes('up.')) header += `layout(std140) uniform PS { vec4 pc[${uCount}]; } up;\n`;
  return header + body;
}

// ---- OPFS cold backing store (identical binary/BroadcastChannel contract to web/gpu.js) ---------------------
async function epochRoomGl(dir) {
  if (typeof EPOCH_ROOM === 'undefined') return null;
  let h = null;
  try {
    const d = await dir.getDirectoryHandle(rnOwnName('snap'), { create: true });
    h = await (await d.getFileHandle('epoch.pages', { create: true })).createSyncAccessHandle();
    h.truncate(EPOCH_ROOM + EPOCH_SPARE); h.truncate(EPOCH_ROOM); return true;
  } catch (e) {
    if (!h || e.name !== 'QuotaExceededError') return null;
    try { h.truncate(0); } catch {}
    return false;
  } finally { try { h?.close(); } catch {} }
}
async function ownKeptGl(dir) {
  if (typeof readCommit !== 'function') return [];
  let f; try { f = await (await (await dir.getDirectoryHandle(rnOwnName('snap'))).getFileHandle('epoch.meta')).getFile(); } catch { return []; }
  const out = [];
  for (let at = 0; at < 4 && at * META < f.size; at++) {
    const w = new Uint32Array(await f.slice(at * META, at * META + W * 4).arrayBuffer());
    if (w.length < W || w[0] !== MAGIC || w[14] > META) continue;
    const b = new Uint8Array(await f.slice(at * META, at * META + w[14]).arrayBuffer());
    const c = readCommit({ read: (d, { at: o }) => { const s = b.subarray(o, o + d.byteLength); new Uint8Array(d.buffer, d.byteOffset, d.byteLength).set(s); return s.length; } }, 0);
    if (c?.mark) out.push({ mark: c.mark, map: c.own });
  }
  return out;
}
async function openOwnStoreGl(report) {
  if (typeof WorkerGlobalScope === 'undefined' || !(self instanceof WorkerGlobalScope)) return null;
  if (typeof navigator === 'undefined' || !navigator.storage?.getDirectory) return null;
  let ah = null, kept = [], logRoom = null;
  try {
    const dir = await navigator.storage.getDirectory();
    const fh = await dir.getFileHandle(rnOwnName('mafia2-own-backing.bin'), { create: true });
    if (typeof fh.createSyncAccessHandle !== 'function') return null;
    kept = await ownKeptGl(dir);
    if (!kept.length) logRoom = await epochRoomGl(dir);
    for (const t = performance.now(); !ah;) try { ah = await fh.createSyncAccessHandle(); }
      catch (e) { if (!kept.length || performance.now() - t > 5000) throw e; await new Promise(f => setTimeout(f, 50)); }
  } catch (e) {
    report?.('gpu_gl.js: OPFS ownStore unavailable: ' + (e?.message || e));
    return null;
  }
  const texMap = new Map(), bufMap = new Map(), freeList = new Map();
  let eof = 0, liveBytes = 0, reads = 0, restores = 0, writeErrs = 0, failed = false;
  let scratch = new Uint8Array(65536);
  const ensureScratch = n => {
    if (n > scratch.byteLength) scratch = new Uint8Array(Math.max(n, Math.min(scratch.byteLength * 2, 16 << 20)));
    return scratch.subarray(0, n);
  };
  const bucket = n => n <= 4096 ? 4096 : n <= (1 << 20) ? 1 << (32 - Math.clz32(n - 1)) : (n + 65535) & ~65535;
  const allocSlot = len => {
    const cap = bucket(len), fl = freeList.get(cap);
    if (fl && fl.length) return { off: fl.pop(), cap };
    const off = eof; eof += cap;
    return { off, cap };
  };
  const reuse = (off, cap) => { let fl = freeList.get(cap); if (!fl) freeList.set(cap, fl = []); fl.push(off); };
  const marks = new Map(), pins = new Map(), dead = new Set(), early = new Set();
  const freeSlot = e => { liveBytes -= e.len; if (pins.has(e.off)) dead.add(e.off); else reuse(e.off, e.cap); };
  const pin = (mark, map) => { marks.set(mark, map); for (let i = 0; i < map.length; i += 7) { const off = map[i + 2] * 4096; pins.set(off, (pins.get(off) || 0) + 1); } };
  const unpin = mark => {
    const map = marks.get(mark); if (!map) { early.add(mark); return; }
    marks.delete(mark);
    for (let i = 0; i < map.length; i += 7) {
      const off = map[i + 2] * 4096, n = pins.get(off) - 1;
      if (n) pins.set(off, n); else { pins.delete(off); if (dead.delete(off)) reuse(off, bucket(map[i + 3])); }
    }
  };
  const nap = new Int32Array(new SharedArrayBuffer(4));
  const put = (buf, o) => { for (let k = 0; ; k++) try { return ah.write(buf, o); } catch (e) { if (e.name !== 'QuotaExceededError' || k === 3) throw e; Atomics.wait(nap, 0, 0, 60); } };
  const writeBytes = (off, u8, srcOff, len) => {
    const v = ensureScratch(len); v.set(u8.subarray(srcOff, srcOff + len));
    try { if (put(v, { at: off }) === len) return true; } catch {}
    writeErrs++; failed = true; store.onFail?.(); return false;
  };
  const forget = (map, key) => { const e = map?.get(key); if (e) { freeSlot(e); map.delete(key); } return false; };
  const readBytes = (off, len) => { const v = ensureScratch(len); try { return ah.read(v, { at: off }) === len ? v : null; } catch { return null; } };
  const store = {
    onFail: null,
    get failed() { return failed; },
    putTex(id, level, layer, w, h, bpr, u8, srcOff, len) {
      let m = texMap.get(id);
      if (failed || !len) return forget(m, (layer << 8) | level);
      if (!m) texMap.set(id, m = new Map());
      const sk = (layer << 8) | level, prev = m.get(sk), cap = bucket(len);
      let off;
      if (prev && prev.cap === cap && !pins.has(prev.off)) { liveBytes += len - prev.len; off = prev.off; }
      else { if (prev) freeSlot(prev); off = allocSlot(len).off; liveBytes += len; }
      m.set(sk, { off, cap, len, w, h, bpr });
      if (!writeBytes(off, u8, srcOff, len)) return forget(m, sk);
      return true;
    },
    putBuf(id, len, u8, srcOff) {
      if (failed || !len) return forget(bufMap, id);
      const prev = bufMap.get(id), cap = bucket(len);
      let off;
      if (prev && prev.cap === cap && !pins.has(prev.off)) { liveBytes += len - prev.len; off = prev.off; }
      else { if (prev) freeSlot(prev); off = allocSlot(len).off; liveBytes += len; }
      bufMap.set(id, { off, cap, len });
      if (!writeBytes(off, u8, srcOff, len)) return forget(bufMap, id);
      return true;
    },
    readTex(id, level, layer, th, pitch, dstU8, dstOff) {
      const e = texMap.get(id)?.get((layer << 8) | level);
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
      const n = Math.min(len, e.len - byteOff), src = readBytes(e.off + byteOff, n);
      if (!src) return false;
      reads++; dstU8.set(src, dstOff);
      if (n < len) dstU8.fill(0, dstOff + n, dstOff + len);
      return true;
    },
    restoreTex(id, level, layer, cb) {
      const e = texMap.get(id)?.get((layer << 8) | level);
      if (!e) return false;
      const src = readBytes(e.off, e.len);
      if (!src) return false;
      restores++; cb(src, e.w, e.h, e.bpr, e.len); return true;
    },
    restoreBuf(id, cb) {
      const e = bufMap.get(id);
      if (!e) return false;
      const src = readBytes(e.off, e.len);
      if (!src) return false;
      restores++; cb(src, e.len); return true;
    },
    freeId(id) {
      const m = texMap.get(id); if (m) { for (const e of m.values()) freeSlot(e); texMap.delete(id); }
      const b = bufMap.get(id); if (b) { freeSlot(b); bufMap.delete(id); }
    },
    clear() {
      if (!marks.size) { texMap.clear(); bufMap.clear(); freeList.clear(); eof = 0; liveBytes = 0; try { ah.truncate(0); } catch {} return; }
      for (const m of texMap.values()) for (const e of m.values()) freeSlot(e);
      for (const e of bufMap.values()) freeSlot(e);
      texMap.clear(); bufMap.clear();
    },
    mark(id) {
      if (early.delete(id)) return;
      const w = [];
      for (const [k, m] of texMap) for (const [sk, e] of m) w.push(k, sk, e.off / 4096, e.len, e.w, e.h, e.bpr);
      for (const [k, e] of bufMap) w.push(k, 0xffffffff, e.off / 4096, e.len, 0, 0, 0);
      const map = Uint32Array.from(w);
      if (failed || marks.has(id)) { bc?.postMessage({ own: 'map', mark: id, map: null }); return; }
      pin(id, map); bc?.postMessage({ own: 'map', mark: id, map });
    },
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
      return { texLevels, bufs: bufMap.size, liveMB: +(liveBytes / 1048576).toFixed(1), fileMB: +(eof / 1048576).toFixed(1), reads, restores, writeErrs };
    },
  };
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

// ---- Software BC1/2/3 decoder (fallback only if WEBGL_compressed_texture_s3tc is absent or 3D/sub-4x4) ------
let bcScratch = new Uint8Array(1 << 20);
function decodeBc(gf, src, off, bpr, w, h, d) {
  const need = w * h * d * 4;
  if (bcScratch.length < need) bcScratch = new Uint8Array(Math.max(need, bcScratch.length * 2));
  const out = bcScratch.subarray(0, need), bx = Math.ceil(w / 4), by = Math.ceil(h / 4), bsz = gf === 1 ? 8 : 16;
  const c = new Uint8Array(16), al = new Uint8Array(8);
  const rgb565 = (v, i) => { c[i] = ((v >> 11) & 31) * 255 / 31 | 0; c[i + 1] = ((v >> 5) & 63) * 255 / 63 | 0; c[i + 2] = (v & 31) * 255 / 31 | 0; c[i + 3] = 255; };
  for (let z = 0; z < d; z++) for (let y = 0; y < by; y++) for (let x = 0; x < bx; x++) {
    let p = off + (z * by + y) * bpr + x * bsz, aLo = 0, aHi = 0;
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

// ---- Context loss wrapper (mirrors startGpu in web/gpu.js) --------------------------------------------------
async function startGpuGL(M, canvas, report, onFirst, opts = {}) {
  let cur = null, size = null, scene = '', replacing = false, stopped = false, firstDone = false;
  const ownStore = opts.ownStore !== undefined ? opts.ownStore : await openOwnStoreGl(report);
  const ownTexBc = new Map();
  const fireFirst = () => { if (!firstDone) { firstDone = true; onFirst?.(); } };
  const settle = state => { try { opts.onSettle?.({ state, pending: 0, lost: true }); } catch {} };
  const open = (first, o) => {
    let me;
    return openGpuGL(M, canvas, report, first, {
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
        await old.ended;
        old.stop();
        if (stopped) return;
        for (let why = ''; !stopped;) {
          try {
            if (opts.newCanvas) canvas = await opts.newCanvas();
            if (stopped) return;
            const g = await open(() => { fireFirst(); settle('ready'); report(`webgl2: first frame on the new context after ${(performance.now() - t0).toFixed(0)} ms`); }, { restore: true });
            if (stopped) { g.stop(); return; }
            if (size) g.setCanvasSize(...size);
            if (scene) g.setScene(scene);
            cur = g;
            break;
          } catch (e) { why = e?.message || String(e); }
          if (performance.now() - t0 > 150000) { stopped = true; report('STOP WebGL2 context lost and not replaced: ' + why); return; }
          await new Promise(f => setTimeout(f, opts.retryMs ?? 250));
        }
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

// ---- Core WebGL2 renderer -----------------------------------------------------------------------------------
async function openGpuGL(M, canvas, report, onFirst, opts) {
  const gl = canvas.getContext('webgl2', {
    antialias: false,
    alpha: false,
    depth: false,
    stencil: false,
    preserveDrawingBuffer: false,
    powerPreference: 'high-performance',
    desynchronized: false,
    failIfMajorPerformanceCaveat: opts.allowSoftware ? false : true,
  });
  if (!gl) throw new Error('WebGL2: no accelerated context');

  const extCbf = gl.getExtension('EXT_color_buffer_float');
  const extCbhf = gl.getExtension('EXT_color_buffer_half_float');
  const extBc = gl.getExtension('WEBGL_compressed_texture_s3tc');
  const extAf = gl.getExtension('EXT_texture_filter_anisotropic');
  const extPar = gl.getExtension('KHR_parallel_shader_compile');
  const extFlin = gl.getExtension('OES_texture_float_linear');
  const extBvi = gl.getExtension('WEBGL_draw_instanced_base_vertex_base_instance');
  const extDbg = gl.getExtension('WEBGL_debug_renderer_info');
  const rendererName = (extDbg && gl.getParameter(extDbg.UNMASKED_RENDERER_WEBGL)) || gl.getParameter(gl.RENDERER) || '?';
  const maxTexDim = gl.getParameter(gl.MAX_TEXTURE_SIZE) || 4096;
  const maxAniso = extAf ? Math.min(16, gl.getParameter(extAf.MAX_TEXTURE_MAX_ANISOTROPY_EXT) || 1) : 1;
  const uboAlign = gl.getParameter(gl.UNIFORM_BUFFER_OFFSET_ALIGNMENT) || 256;
  if (!opts.allowSoftware && /swiftshader|llvmpipe|software|microsoft basic/i.test(rendererName))
    throw new Error('WebGL2: software renderer rejected (' + rendererName + ')');
  if (!extCbf) throw new Error('WebGL2: missing EXT_color_buffer_float');
  if (uboAlign > 256) throw new Error('WebGL2: UNIFORM_BUFFER_OFFSET_ALIGNMENT ' + uboAlign + ' > 256');

  report(`gpu_gl.js: WebGL2 ${rendererName}; par=${!!extPar} s3tc=${!!extBc} f32lin=${!!extFlin} cbf=${!!extCbf} af=${maxAniso} bvi=${!!extBvi} uboAlign=${uboAlign}`);

  let errors = 0, lost = false, stopped = false, pumping = false;
  let pcTimer = 0, paceTimer = 0, rafTimer = 0, qPollTimer = 0, paceRafOn = true, paceHeld = null;
  const onAbort = gpuWaitGroup();
  const fail = msg => { throw new Error('gpu_gl.js: ' + msg); };
  const once = new Set(), note = (k, msg) => { if (!once.has(k)) { once.add(k); report('gpu_gl.js: ' + msg); } };
  const box = M._rn_gpu_mailbox() >>> 2;
  if (!M.HEAPF32 || M.HEAPF32.buffer !== M.HEAPU8.buffer) M.HEAPF32 = new Float32Array(M.HEAPU8.buffer);
  const views = () => {
    const b = M.wasmMemory?.buffer;
    if (b && M.HEAPU8.buffer !== b) {
      M.HEAPU8 = new Uint8Array(b); M.HEAP32 = new Int32Array(b); M.HEAPU32 = new Uint32Array(b); M.HEAPF32 = new Float32Array(b);
    }
  };
  views();
  if (M.HEAPU32[box + B_ABI] !== GPU_ABI) fail(`host/gpu.h is ABI ${M.HEAPU32[box + B_ABI]}, this file ${GPU_ABI}`);

  const asked = { shown: Atomics.load(M.HEAP32, box + B_SHOWN), reads: Atomics.load(M.HEAP32, box + B_READS), queries: Atomics.load(M.HEAP32, box + B_QUERIES) };
  function postAnswered() {
    for (const [w, n] of [[B_SHOWN, asked.shown], [B_READS, asked.reads], [B_QUERIES, asked.queries]]) {
      Atomics.store(M.HEAP32, box + w, n | 0); ringNotify(M.HEAP32, box, w);
    }
  }
  const writeGuest32 = (ptr, v) => {
    views();
    if (ptr && ptr % 4 === 0 && ptr + 4 <= M.HEAPU8.length) {
      if (typeof SharedArrayBuffer !== 'undefined' && M.HEAPU32.buffer instanceof SharedArrayBuffer) Atomics.store(M.HEAPU32, ptr >>> 2, v >>> 0);
      else M.HEAPU32[ptr >>> 2] = v >>> 0;
    }
  };

  // Probe whether WebGL2 accepts SharedArrayBuffer-backed typed arrays directly.
  let sabOk = true;
  if (typeof SharedArrayBuffer !== 'undefined' && M.HEAPU8.buffer instanceof SharedArrayBuffer) {
    const pb = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, pb);
    try { gl.bufferData(gl.ARRAY_BUFFER, M.HEAPU8, gl.STATIC_DRAW, 0, 4); }
    catch { sabOk = false; note('sab', 'WebGL2 rejects SharedArrayBuffer views: using staging copy'); }
    gl.bindBuffer(gl.ARRAY_BUFFER, null);
    gl.deleteBuffer(pb);
  }
  let sabScratch = new Uint8Array(0);
  const nonSab = (u8, off, len) => {
    if (sabOk || !(u8.buffer instanceof SharedArrayBuffer)) return null;
    if (len > sabScratch.byteLength) sabScratch = new Uint8Array(Math.max(len, sabScratch.byteLength * 2, 65536));
    const v = sabScratch.subarray(0, len);
    v.set(u8.subarray(off, off + len));
    return v;
  };
  let swapScratch = new Uint8Array(0);
  const swapRB = (u8, off, len) => {
    if (len > swapScratch.byteLength) swapScratch = new Uint8Array(Math.max(len, swapScratch.byteLength * 2, 65536));
    const o = swapScratch.subarray(0, len);
    o.set(u8.subarray(off, off + len));
    for (let i = 0; i < len; i += 4) { const b = o[i]; o[i] = o[i + 2]; o[i + 2] = b; }
    return o;
  };

  const ownStore = opts.ownStore || null;
  const ownTexBc = opts.ownTexBc || new Map();
  Atomics.store(M.HEAP32, box + B_OWN, ownStore && !ownStore.failed ? 1 : 2);
  if (ownStore) ownStore.onFail = () => { Atomics.store(M.HEAP32, box + B_OWN, 2); report('gpu_gl.js: ownStore disk full'); };

  const qPending = [], qLiveBatches = [];
  function answerPendingQueriesOnLost() {
    for (const batch of qLiveBatches) {
      for (const e of batch.ends) if (e.kind === 1) writeGuest32(e.ptr, 1024);
    }
    qLiveBatches.length = 0;
    for (const e of qPending) if (e.kind === 1) writeGuest32(e.ptr, 1024);
    qPending.length = 0;
  }
  function handleContextLost(e) {
    e?.preventDefault?.();
    if (lost) return;
    lost = true;
    onAbort.cancel();
    report('webgl2: context lost');
    if (pcTimer) { clearTimeout(pcTimer); pcTimer = 0; }
    if (paceTimer) { clearTimeout(paceTimer); paceTimer = 0; }
    if (rafTimer) { clearInterval(rafTimer); rafTimer = 0; }
    if (qPollTimer) { clearTimeout(qPollTimer); qPollTimer = 0; }
    paceRafOn = false; paceHeld = null;
    if (pumping) {
      views();
      answerPendingQueriesOnLost();
      postAnswered();
      Atomics.notify(M.HEAP32, box + B_SEQ);
    }
    opts.onLost?.();
  }
  canvas.addEventListener?.('webglcontextlost', handleContextLost, false);

  // ---- Screen present & blit helper programs ----------------------------------------------------------------
  function buildSimpleProg(vsSrc, fsSrc) {
    const v = gl.createShader(gl.VERTEX_SHADER), f = gl.createShader(gl.FRAGMENT_SHADER);
    gl.shaderSource(v, vsSrc); gl.compileShader(v);
    gl.shaderSource(f, fsSrc); gl.compileShader(f);
    const p = gl.createProgram(); gl.attachShader(p, v); gl.attachShader(p, f); gl.linkProgram(p);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) fail('helper prog: ' + gl.getProgramInfoLog(p) + ' ' + gl.getShaderInfoLog(v) + ' ' + gl.getShaderInfoLog(f));
    gl.deleteShader(v); gl.deleteShader(f);
    return p;
  }
  const FULL_VS = `#version 300 es
out vec2 v_uv;
void main(){
  vec2 q = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  gl_Position = vec4(q * 2.0 - 1.0, 0.0, 1.0);
  v_uv = vec2(q.x, 1.0 - q.y);
}`;
  // Default framebuffer y=0 is bottom; our RT has top row at y=0, so v_uv=(q.x, 1-q.y) reads top row at top of canvas.
  const PRES_FS = `#version 300 es
precision highp float;
uniform highp sampler2D u_src;
uniform highp sampler2D u_lut;
uniform int u_gamma;
in vec2 v_uv;
layout(location=0) out vec4 o_col;
void main(){
  vec3 c = texture(u_src, v_uv).rgb;
  if (u_gamma != 0) {
    ivec3 idx = clamp(ivec3(c * 255.0 + 0.5), ivec3(0), ivec3(255));
    c = vec3(texelFetch(u_lut, ivec2(idx.x, 0), 0).r, texelFetch(u_lut, ivec2(idx.y, 0), 0).g, texelFetch(u_lut, ivec2(idx.z, 0), 0).b);
  }
  o_col = vec4(c, 1.0);
}`;
  // Offscreen blit (top row at y=0 in both src and dst -> no Y flip!).
  const BLIT_VS = `#version 300 es
uniform vec4 u_rect;
out vec2 v_uv;
void main(){
  vec2 q = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  gl_Position = vec4(q.x * 2.0 - 1.0, q.y * 2.0 - 1.0, 0.0, 1.0);
  v_uv = u_rect.xy + q * u_rect.zw;
}`;
  const BLIT_FS = `#version 300 es
precision highp float;
uniform highp sampler2D u_src;
in vec2 v_uv;
layout(location=0) out vec4 o_col;
void main(){ o_col = texture(u_src, v_uv); }`;
  const BLIT_DEPTH_FS = `#version 300 es
precision highp float;
uniform highp sampler2D u_src;
in vec2 v_uv;
void main(){ gl_FragDepth = texture(u_src, v_uv).r; }`;

  const presProg = buildSimpleProg(FULL_VS, PRES_FS);
  gl.useProgram(presProg);
  gl.uniform1i(gl.getUniformLocation(presProg, 'u_src'), 0);
  gl.uniform1i(gl.getUniformLocation(presProg, 'u_lut'), 1);
  const presGammaLoc = gl.getUniformLocation(presProg, 'u_gamma');

  const blitProg = buildSimpleProg(BLIT_VS, BLIT_FS);
  gl.useProgram(blitProg);
  gl.uniform1i(gl.getUniformLocation(blitProg, 'u_src'), 0);
  const blitRectLoc = gl.getUniformLocation(blitProg, 'u_rect');

  const blitDepthProg = buildSimpleProg(BLIT_VS, BLIT_DEPTH_FS);
  gl.useProgram(blitDepthProg);
  gl.uniform1i(gl.getUniformLocation(blitDepthProg, 'u_src'), 0);
  const blitDepthRectLoc = gl.getUniformLocation(blitDepthProg, 'u_rect');

  const emptyVao = gl.createVertexArray();
  const mainVao = gl.createVertexArray();
  gl.bindVertexArray(mainVao);

  const linearSampler = gl.createSampler();
  gl.samplerParameteri(linearSampler, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
  gl.samplerParameteri(linearSampler, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
  gl.samplerParameteri(linearSampler, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
  gl.samplerParameteri(linearSampler, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
  const nearestSampler = gl.createSampler();
  gl.samplerParameteri(nearestSampler, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
  gl.samplerParameteri(nearestSampler, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
  gl.samplerParameteri(nearestSampler, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
  gl.samplerParameteri(nearestSampler, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);

  // Dummy textures for unbound stages (black 0,0,0,255; depth 1.0).
  const mkDummyTex = (target, isCube, is3d, isDepth) => {
    const t = gl.createTexture();
    gl.bindTexture(target, t);
    if (is3d) {
      gl.texStorage3D(target, 1, gl.RGBA8, 1, 1, 1);
      gl.texSubImage3D(target, 0, 0, 0, 0, 1, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([0, 0, 0, 255]));
    } else if (isDepth) {
      gl.texStorage2D(target, 1, gl.DEPTH24_STENCIL8, 1, 1);
      const f = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, f);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.TEXTURE_2D, t, 0);
      gl.clearDepth(1); gl.clear(gl.DEPTH_BUFFER_BIT);
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      gl.deleteFramebuffer(f);
    } else {
      gl.texStorage2D(target, 1, gl.RGBA8, 1, 1);
      const px = new Uint8Array([0, 0, 0, 255]);
      if (isCube) for (let k = 0; k < 6; k++) gl.texSubImage2D(gl.TEXTURE_CUBE_MAP_POSITIVE_X + k, 0, 0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
      else gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px);
    }
    return t;
  };
  const dummyTex = {
    '2d': mkDummyTex(gl.TEXTURE_2D, false, false, false),
    cube: mkDummyTex(gl.TEXTURE_CUBE_MAP, true, false, false),
    '3d': mkDummyTex(gl.TEXTURE_3D, false, true, false),
    depth: mkDummyTex(gl.TEXTURE_2D, false, false, true),
  };

  // Gamma LUT texture (256x1 RGBA8)
  const lutTex = gl.createTexture();
  gl.bindTexture(gl.TEXTURE_2D, lutTex);
  gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 256, 1);
  const lutData = new Uint8Array(1024);
  for (let i = 0; i < 256; i++) lutData.set([i, i, i, 255], 4 * i);
  gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 256, 1, gl.RGBA, gl.UNSIGNED_BYTE, lutData);
  let gammaId = true;

  // ---- Resource tables --------------------------------------------------------------------------------------
  const res = new Map(), bufs = new Map(), shaders = new Map(), decls = new Map();
  const pipeArr = [], bindArr = [];
  const fbos = new Map(); // key -> { fbo, rtId, dsId }
  const fbosByImg = new Map(); // imgId -> Set<key>
  const samplers = new Map();

  // Dynamic packet arenas (vtx, idx, uni)
  const vbuf = gl.createBuffer(), ibuf = gl.createBuffer(), ubuf = gl.createBuffer();
  let vcap = 0, icap = 0, ucap = GPU_VC_BYTES;
  gl.bindBuffer(gl.UNIFORM_BUFFER, ubuf);
  gl.bufferData(gl.UNIFORM_BUFFER, ucap, gl.STREAM_DRAW);

  // ---- Dirty-state tracker (eliminates ~90% of WebGL2 state calls per frame) -------------------------------
  const GS = {
    fbo: undefined, prog: null,
    vpX: -1, vpY: -1, vpW: -1, vpH: -1, zMin: -1, zMax: -1,
    scOn: -1, scX: -1, scY: -1, scW: -1, scH: -1,
    zEn: -1, zWr: -1, zFn: -1,
    cullEn: -1, cullFace: -1,
    blendEn: -1, bSrcC: -1, bDstC: -1, bSrcA: -1, bDstA: -1, bEqC: -1, bEqA: -1, bf: -1,
    cMask: -1,
    stEn: -1, stWMask: -1, stRef: -1, stKey: '',
    poEn: -1, poSlope: NaN,
    ub0: -1, ub0Sz: -1, ub1: -1, ub1Sz: -1, ub2: -1,
    ib: null,
    texUnit: new Array(16).fill(null),
    sampUnit: new Array(16).fill(null),
    attrMask: 0,
    attrBuf: new Array(16).fill(null),
    attrDiv: new Int32Array(16),
    attrKey: new Array(16).fill(''),
  };
  function resetGlState() {
    GS.fbo = undefined; GS.prog = null;
    GS.vpX = GS.vpY = GS.vpW = GS.vpH = GS.zMin = GS.zMax = -1;
    GS.scOn = GS.scX = GS.scY = GS.scW = GS.scH = -1;
    GS.zEn = GS.zWr = GS.zFn = GS.cullEn = GS.cullFace = -1;
    GS.blendEn = GS.bSrcC = GS.bDstC = GS.bSrcA = GS.bDstA = GS.bEqC = GS.bEqA = GS.bf = -1;
    GS.cMask = GS.stEn = GS.stWMask = GS.stRef = -1; GS.stKey = '';
    GS.poEn = -1; GS.poSlope = NaN;
    GS.ub0 = GS.ub0Sz = GS.ub1 = GS.ub1Sz = GS.ub2 = -1;
    GS.ib = null;
    GS.texUnit.fill(null); GS.sampUnit.fill(null);
    GS.attrKey.fill('');
  }
  const setCap = (cap, field, on) => {
    const v = on ? 1 : 0;
    if (GS[field] !== v) { GS[field] = v; if (v) gl.enable(cap); else gl.disable(cap); }
  };

  // ---- Format mapping ---------------------------------------------------------------------------------------
  // [internalFormat, uploadFormat, uploadType, bpt, isBc, readFormat, readType]
  const GL_FMT = [
    [gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, 4, 0, gl.RGBA, gl.UNSIGNED_BYTE],                                         // 0 GF_BGRA8 (RB swapped)
    [extBc ? extBc.COMPRESSED_RGBA_S3TC_DXT1_EXT : gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, 8, 1, gl.RGBA, gl.UNSIGNED_BYTE], // 1 BC1
    [extBc ? extBc.COMPRESSED_RGBA_S3TC_DXT3_EXT : gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, 16, 1, gl.RGBA, gl.UNSIGNED_BYTE], // 2 BC2
    [extBc ? extBc.COMPRESSED_RGBA_S3TC_DXT5_EXT : gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, 16, 1, gl.RGBA, gl.UNSIGNED_BYTE], // 3 BC3
    [gl.RGBA16F, gl.RGBA, gl.HALF_FLOAT, 8, 0, gl.RGBA, gl.HALF_FLOAT],                                              // 4 RGBA16F
    [gl.RG16F, gl.RG, gl.HALF_FLOAT, 4, 0, gl.RG, gl.HALF_FLOAT],                                                    // 5 RG16F
    [gl.R16F, gl.RED, gl.HALF_FLOAT, 2, 0, gl.RED, gl.HALF_FLOAT],                                                   // 6 R16F
    [gl.RGBA32F, gl.RGBA, gl.FLOAT, 16, 0, gl.RGBA, gl.FLOAT],                                                       // 7 RGBA32F
    [gl.RG32F, gl.RG, gl.FLOAT, 8, 0, gl.RG, gl.FLOAT],                                                              // 8 RG32F
    [gl.R32F, gl.RED, gl.FLOAT, 4, 0, gl.RED, gl.FLOAT],                                                             // 9 R32F
    [gl.RGB10_A2, gl.RGBA, gl.UNSIGNED_INT_2_10_10_10_REV, 4, 0, gl.RGBA, gl.UNSIGNED_INT_2_10_10_10_REV],           // 10 RGB10A2
    [gl.RG32F, gl.RG, gl.FLOAT, 8, 0, gl.RG, gl.FLOAT],                                                              // 11 RG16 -> RG32F
    [gl.DEPTH24_STENCIL8, gl.DEPTH_STENCIL, gl.UNSIGNED_INT_24_8, 4, 0, 0, 0],                                       // 12 DEPTH
    [0, 0, 0, 0, 0, 0, 0],                                                                                           // 13 NONE
    [gl.RGBA8_SNORM, gl.RGBA, gl.BYTE, 4, 0, gl.RGBA, gl.BYTE],                                                      // 14 RGBA8S
  ];
  const GL_BLEND = [0, gl.ZERO, gl.ONE, gl.SRC_COLOR, gl.ONE_MINUS_SRC_COLOR, gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA,
    gl.DST_ALPHA, gl.ONE_MINUS_DST_ALPHA, gl.DST_COLOR, gl.ONE_MINUS_DST_COLOR, gl.SRC_ALPHA_SATURATE, 0, 0,
    gl.CONSTANT_COLOR, gl.ONE_MINUS_CONSTANT_COLOR];
  const GL_EQ = [0, gl.FUNC_ADD, gl.FUNC_SUBTRACT, gl.FUNC_REVERSE_SUBTRACT, gl.MIN, gl.MAX];
  const GL_SOP = [0, gl.KEEP, gl.ZERO, gl.REPLACE, gl.INCR, gl.DECR, gl.INVERT, gl.INCR_WRAP, gl.DECR_WRAP];
  const GL_TOPO = [0, gl.POINTS, gl.LINES, gl.LINE_STRIP, gl.TRIANGLES, gl.TRIANGLE_STRIP];
  const GL_ADDR = [0, gl.REPEAT, gl.MIRRORED_REPEAT, gl.CLAMP_TO_EDGE, gl.CLAMP_TO_EDGE, gl.CLAMP_TO_EDGE];
  // D3DDECLTYPE 0..16
  const V_TYPE = [gl.FLOAT, gl.FLOAT, gl.FLOAT, gl.FLOAT, gl.UNSIGNED_BYTE, gl.UNSIGNED_BYTE, gl.SHORT, gl.SHORT,
    gl.UNSIGNED_BYTE, gl.SHORT, gl.SHORT, gl.UNSIGNED_SHORT, gl.UNSIGNED_SHORT, gl.UNSIGNED_INT_2_10_10_10_REV,
    gl.INT_2_10_10_10_REV, gl.HALF_FLOAT, gl.HALF_FLOAT];
  const V_COMP = [1, 2, 3, 4, 4, 4, 2, 4, 4, 2, 4, 2, 4, 4, 4, 2, 4];
  const V_NORM = [0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 1, 1, 1, 0, 1, 0, 0];

  const lvlW = (img, lvl) => Math.max(1, img.w >> (lvl & 255));
  const lvlH = (img, lvl) => Math.max(1, img.h >> (lvl & 255));

  // ---- Images & FBOs ----------------------------------------------------------------------------------------
  function dropFbosFor(id) {
    const ks = fbosByImg.get(id);
    if (!ks) return;
    for (const k of ks) {
      const e = fbos.get(k);
      if (e) {
        if (GS.fbo === e.fbo) GS.fbo = undefined;
        gl.deleteFramebuffer(e.fbo);
        fbos.delete(k);
        const other = e.rtId === id ? e.dsId : e.rtId;
        if (other && other !== id) fbosByImg.get(other)?.delete(k);
      }
    }
    fbosByImg.delete(id);
  }
  function regFboImg(id, key) {
    if (!id) return;
    let s = fbosByImg.get(id);
    if (!s) fbosByImg.set(id, s = new Set());
    s.add(key);
  }
  function newImage(id, o) {
    freeObj(id);
    const gf = o.gf, fd = GL_FMT[gf];
    if (!fd) fail('unsupported image format ' + gf);
    ownTexBc.set(id, !!GF_BC[gf]);
    const img = {
      id, gf, w: o.w, h: o.h, d: o.d || 1, levels: o.levels || 1, layers: o.layers || 1,
      dim: o.dim || '2d', target: !!o.target, depth: gf === GF_DEPTH,
      tex: null, glTarget: 0, intFmt: fd[0], bc: !!fd[4], bcSw: 0, sized: null,
    };
    if (gf === GF_NONE) { res.set(id, img); return img; }
    if (img.bc && (!extBc || img.dim === '3d' || img.w < 4 || img.h < 4)) {
      img.bcSw = gf; img.bc = false; img.intFmt = gl.RGBA8;
    } else if (img.bc && (img.w % 4 || img.h % 4)) {
      img.w = (img.w + 3) & ~3; img.h = (img.h + 3) & ~3;
    }
    img.glTarget = img.dim === '3d' ? gl.TEXTURE_3D : img.layers === 6 ? gl.TEXTURE_CUBE_MAP : gl.TEXTURE_2D;
    img.tex = gl.createTexture();
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(img.glTarget, img.tex);
    GS.texUnit[0] = null;
    if (img.dim === '3d') gl.texStorage3D(gl.TEXTURE_3D, img.levels, img.intFmt, img.w, img.h, img.d);
    else gl.texStorage2D(img.glTarget, img.levels, img.intFmt, img.w, img.h);
    // Default clamp/nearest so newly created textures are complete before sampler binding.
    gl.texParameteri(img.glTarget, gl.TEXTURE_MIN_FILTER, img.levels > 1 ? gl.NEAREST_MIPMAP_NEAREST : gl.NEAREST);
    gl.texParameteri(img.glTarget, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    res.set(id, img);
    return img;
  }
  function sizedDepth(ds, w, h) {
    const k = w + 'x' + h;
    let s = ds.sized?.get(k);
    if (!s) {
      const tex = gl.createTexture();
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, tex);
      GS.texUnit[0] = null;
      gl.texStorage2D(gl.TEXTURE_2D, 1, gl.DEPTH24_STENCIL8, w, h);
      s = { tex, w, h, fresh: true };
      (ds.sized ||= new Map()).set(k, s);
    }
    return s;
  }
  function getFbo(rtId, dsId, rtl = 0) {
    const key = rtId + '/' + dsId + '/' + rtl;
    const hit = fbos.get(key);
    if (hit) return hit;
    const rt = rtId ? res.get(rtId) : null;
    const ds = dsId ? res.get(dsId) : null;
    const hasC = !!(rt && rt.tex);
    const fbo = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    GS.fbo = fbo;
    let w = 0, h = 0, dsTex = ds?.tex || null, freshDs = null;
    if (hasC) {
      const face = rtl >>> 8, mip = rtl & 255;
      const target = rt.layers === 6 ? gl.TEXTURE_CUBE_MAP_POSITIVE_X + face : gl.TEXTURE_2D;
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, target, rt.tex, mip);
      w = lvlW(rt, rtl); h = lvlH(rt, rtl);
      if (ds && (ds.w !== w || ds.h !== h)) {
        const s = sizedDepth(ds, w, h);
        dsTex = s.tex;
        if (s.fresh) { s.fresh = false; freshDs = true; }
      }
    } else {
      gl.drawBuffers([gl.NONE]);
      gl.readBuffer(gl.NONE);
      if (ds) { w = ds.w; h = ds.h; }
    }
    if (dsTex) gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.TEXTURE_2D, dsTex, 0);
    if (freshDs) {
      gl.disable(gl.SCISSOR_TEST); GS.scOn = 0;
      gl.depthMask(true); GS.zWr = 1;
      gl.stencilMask(0xff); GS.stWMask = 0xff;
      gl.clearDepth(1); gl.clearStencil(0);
      gl.clear(gl.DEPTH_BUFFER_BIT | gl.STENCIL_BUFFER_BIT);
    }
    const status = gl.checkFramebufferStatus(gl.FRAMEBUFFER);
    if (status !== gl.FRAMEBUFFER_COMPLETE) {
      note('fbo_' + status, `incomplete FBO ${key} status=0x${status.toString(16)} rt=${rt?.gf} ds=${ds?.gf}`);
    }
    const entry = { fbo, rtId, dsId, w, h };
    fbos.set(key, entry);
    regFboImg(rtId, key);
    regFboImg(dsId, key);
    return entry;
  }

  let bcPackScratch = new Uint8Array(0);
  function uploadTexBytes(img, level, layer, x, y, w, th, d, bpr, u8, p, byteLen) {
    if (!img || !img.tex || level >= img.levels) return;
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(img.glTarget, img.tex);
    GS.texUnit[0] = null;
    const target = img.layers === 6 ? gl.TEXTURE_CUBE_MAP_POSITIVE_X + layer : img.glTarget;
    if (img.bcSw) {
      const rgba = decodeBc(img.bcSw, u8, p, bpr, w, th, d);
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
      if (img.dim === '3d') gl.texSubImage3D(gl.TEXTURE_3D, level, x, y, layer, w, th, d, gl.RGBA, gl.UNSIGNED_BYTE, rgba);
      else gl.texSubImage2D(target, level, x, y, w, th, gl.RGBA, gl.UNSIGNED_BYTE, rgba);
      return;
    }
    if (img.bc) {
      const bsz = img.gf === GF_BC1 ? 8 : 16;
      const bw = Math.ceil(w / 4), bh = Math.ceil(th / 4);
      const cw = Math.min(w, lvlW(img, level) - x);
      const ch = Math.min(th, lvlH(img, level) - y);
      if (cw <= 0 || ch <= 0) return;
      const rowBytes = bw * bsz, tightLen = rowBytes * bh;
      let src = u8, srcOff = p, srcLen = tightLen;
      if (bpr !== rowBytes || !sabOk) {
        if (bcPackScratch.byteLength < tightLen) bcPackScratch = new Uint8Array(Math.max(tightLen, bcPackScratch.byteLength * 2, 65536));
        if (bpr === rowBytes) bcPackScratch.set(u8.subarray(p, p + tightLen), 0);
        else for (let r = 0; r < bh; r++) bcPackScratch.set(u8.subarray(p + r * bpr, p + r * bpr + rowBytes), r * rowBytes);
        src = bcPackScratch; srcOff = 0;
      }
      gl.compressedTexSubImage2D(target, level, x, y, cw, ch, img.intFmt, src, srcOff, srcLen);
      return;
    }
    const fd = GL_FMT[img.gf], fmt = fd[1], ty = fd[2], bpt = fd[3];
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
    if (img.gf === GF_BGRA8) {
      const rowB = w * 4, tight = rowB * th * d;
      let buf;
      if (bpr === rowB) {
        buf = swapRB(u8, p, tight);
      } else {
        if (swapScratch.byteLength < tight) swapScratch = new Uint8Array(Math.max(tight, swapScratch.byteLength * 2, 65536));
        buf = swapScratch.subarray(0, tight);
        for (let z = 0; z < d; z++) for (let r = 0; r < th; r++) {
          const sp = p + (z * th + r) * bpr, dp = (z * th + r) * rowB;
          for (let c = 0; c < rowB; c += 4) {
            buf[dp + c] = u8[sp + c + 2]; buf[dp + c + 1] = u8[sp + c + 1]; buf[dp + c + 2] = u8[sp + c]; buf[dp + c + 3] = u8[sp + c + 3];
          }
        }
      }
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
      if (img.dim === '3d') gl.texSubImage3D(gl.TEXTURE_3D, level, x, y, layer, w, th, d, fmt, ty, buf);
      else gl.texSubImage2D(target, level, x, y, w, th, fmt, ty, buf);
      return;
    }
    if (img.gf === GF_RG16) {
      const n = w * th * d * 2, out = new Float32Array(n);
      const dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
      for (let z = 0; z < d; z++) for (let r = 0; r < th; r++) {
        const sp = p + (z * th + r) * bpr;
        for (let c = 0; c < w; c++) {
          const o = ((z * th + r) * w + c) * 2;
          out[o] = dv.getUint16(sp + c * 4, true) / 65535;
          out[o + 1] = dv.getUint16(sp + c * 4 + 2, true) / 65535;
        }
      }
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
      if (img.dim === '3d') gl.texSubImage3D(gl.TEXTURE_3D, level, x, y, layer, w, th, d, gl.RG, gl.FLOAT, out);
      else gl.texSubImage2D(target, level, x, y, w, th, gl.RG, gl.FLOAT, out);
      return;
    }
    // Typed views for HALF_FLOAT / FLOAT / RGB10_A2 / RGBA8_SNORM
    const rows = th * d, needB = bpr * rows;
    const raw = nonSab(u8, p, needB) || u8.subarray(p, p + needB);
    let view;
    if (ty === gl.HALF_FLOAT) view = new Uint16Array(raw.buffer, raw.byteOffset, raw.byteLength >>> 1);
    else if (ty === gl.FLOAT) view = new Float32Array(raw.buffer, raw.byteOffset, raw.byteLength >>> 2);
    else if (ty === gl.UNSIGNED_INT_2_10_10_10_REV) view = new Uint32Array(raw.buffer, raw.byteOffset, raw.byteLength >>> 2);
    else if (ty === gl.BYTE) view = new Int8Array(raw.buffer, raw.byteOffset, raw.byteLength);
    else view = raw;
    gl.pixelStorei(gl.UNPACK_ROW_LENGTH, bpr === w * bpt ? 0 : (bpr / bpt) | 0);
    if (img.dim === '3d') gl.texSubImage3D(gl.TEXTURE_3D, level, x, y, layer, w, th, d, fmt, ty, view);
    else gl.texSubImage2D(target, level, x, y, w, th, fmt, ty, view);
    gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
  }

  function texData(h, u8, blob, a) {
    const id = h[a], img = res.get(id);
    if (!img || !img.tex) { note('texdata', 'data for unknown texture ' + id); return; }
    const level = h[a + 1], rawLayer = h[a + 2], ownBack = (rawLayer & 0x10000) !== 0, layer = rawLayer & 0xffff;
    const x = h[a + 3], y = h[a + 4];
    if (level >= img.levels) return;
    const w = h[a + 5], th = h[a + 6], d = Math.max(1, h[a + 7]), bpr = h[a + 8], p = blob + h[a + 9];
    const rows = (img.bc || img.bcSw) ? Math.ceil(th / 4) : th;
    const byteLen = Math.min(bpr * rows * d, u8.byteLength - p);
    if (ownBack && ownStore) ownStore.putTex(id, level, layer, w, th, bpr, u8, p, byteLen);
    uploadTexBytes(img, level, layer, x, y, w, th, d, bpr, u8, p, byteLen);
  }

  // ---- Samplers & Bind Groups -------------------------------------------------------------------------------
  const afForce = opts.af === undefined || opts.af === null || opts.af === '' ? 16 : Math.max(0, Math.min(16, opts.af | 0));
  function getSampler(w, t, cmp, unf) {
    const au = w[t + T_AU], av = w[t + T_AV], aw = w[t + T_AW], mag = w[t + T_MAG], min = w[t + T_MIN],
      mip = w[t + T_MIP], aniso = w[t + T_ANISO], maxLvl = w[t + T_MAXLEVEL];
    const key = `${au}/${av}/${aw}/${mag}/${min}/${mip}/${aniso}/${maxLvl}/${cmp}/${unf}`;
    let s = samplers.get(key);
    if (s) return s;
    s = gl.createSampler();
    gl.samplerParameteri(s, gl.TEXTURE_WRAP_S, GL_ADDR[au] || gl.REPEAT);
    gl.samplerParameteri(s, gl.TEXTURE_WRAP_T, GL_ADDR[av] || gl.REPEAT);
    gl.samplerParameteri(s, gl.TEXTURE_WRAP_R, GL_ADDR[aw] || gl.REPEAT);
    const lin = !unf && (cmp || min >= 2);
    gl.samplerParameteri(s, gl.TEXTURE_MAG_FILTER, !unf && (cmp || mag >= 2) ? gl.LINEAR : gl.NEAREST);
    gl.samplerParameteri(s, gl.TEXTURE_MIN_FILTER,
      cmp ? gl.LINEAR :
      !mip ? (lin ? gl.LINEAR : gl.NEAREST) :
      (mip >= 2 && !unf) ? (lin ? gl.LINEAR_MIPMAP_LINEAR : gl.NEAREST_MIPMAP_LINEAR) :
      (lin ? gl.LINEAR_MIPMAP_NEAREST : gl.NEAREST_MIPMAP_NEAREST));
    if (maxLvl) gl.samplerParameterf(s, gl.TEXTURE_MIN_LOD, maxLvl);
    if (!mip) gl.samplerParameterf(s, gl.TEXTURE_MAX_LOD, maxLvl || 0);
    if (cmp) {
      gl.samplerParameteri(s, gl.TEXTURE_COMPARE_MODE, gl.COMPARE_REF_TO_TEXTURE);
      gl.samplerParameteri(s, gl.TEXTURE_COMPARE_FUNC, gl.LEQUAL);
    } else if (extAf && maxAniso > 1 && !unf) {
      let want = 1;
      if ((min === 3 || mag === 3) && aniso > 1 && mip !== 1) want = Math.min(maxAniso, Math.max(aniso, afForce));
      else if (afForce > 1 && mag >= 2 && min >= 2 && mip >= 2) want = Math.min(maxAniso, afForce);
      if (want > 1) gl.samplerParameterf(s, extAf.TEXTURE_MAX_ANISOTROPY_EXT, want);
    }
    samplers.set(key, s);
    return s;
  }

  function makeBinds(id, h, a) {
    const mask = h[a + 1], cube = h[a + 2], vol = h[a + 3], cmp = h[a + 4], f32m = extFlin ? 0 : h[a + 5];
    const base = a + 6 - D_TEX, list = [];
    for (let s = 0; s < GPU_STAGES; s++) if (mask >> s & 1) {
      const t = base + D_TEX + D_TEXN * s, tid = h[t + T_ID], img = res.get(tid);
      if (h[t + T_SRGB]) note('tsrgb', 'D3DSAMP_SRGBTEXTURE seen in live game');
      const c = (cmp >> s) & 1, u = (f32m >> s) & 1, isCube = (cube >> s) & 1, isVol = (vol >> s) & 1;
      let target, tex;
      if (c) { target = gl.TEXTURE_2D; tex = (img && img.depth && img.tex) ? img.tex : dummyTex.depth; }
      else if (img && img.tex && !img.depth && (isCube ? img.layers === 6 : isVol ? img.dim === '3d' : img.dim === '2d' && img.layers === 1)) {
        target = img.glTarget; tex = img.tex;
      } else {
        target = isCube ? gl.TEXTURE_CUBE_MAP : isVol ? gl.TEXTURE_3D : gl.TEXTURE_2D;
        tex = isCube ? dummyTex.cube : isVol ? dummyTex['3d'] : dummyTex['2d'];
      }
      list.push({ s, tid, target, tex, samp: getSampler(h, t, c, u) });
    }
    bindArr[id] = list;
  }

  // ---- Async parallel shader & program compilation + seed prewarm -------------------------------------------
  const usePcf4 = !!opts.toyotaShadows;
  const useCompact = opts.compactUniforms !== false;
  const shaderText = (code, isPs) => {
    const c = useCompact ? compactUniforms(code, isPs) : { code, count: isPs ? 224 : 256, rel: true };
    let out = c.code;
    if (isPs && usePcf4) out = collapseShadowPcf4(out);
    return { code: out, uCount: c.count, rel: c.rel };
  };
  const shaderHash = (isPs, inputs, code) => objHash((isPs ? 'p' : 'v') + inputs.join(',') + '|' + code);
  const textDec = new TextDecoder();
  function parseShader(h, u8, a) {
    const n = h[a + 2], m = h[a + 3], p = (a + 22 + n) * 4, isPs = h[a + 1] === 1;
    const raw = textDec.decode(u8.slice(p, p + m));
    const st = shaderText(raw, isPs);
    const inputs = Array.from(h.subarray(a + 4, a + 20));
    return {
      isPs, code: st.code, uCount: st.uCount, rel: st.rel, inputs,
      texMask: h[a + 20] & 0xffff, cubeMask: h[a + 20] >>> 16, cmpMask: h[a + 21] & 0xffff, volMask: h[a + 21] >>> 16,
      hash: shaderHash(isPs, inputs, st.code),
      voMask: computeVoMask(st.code, isPs),
      sem: isPs ? semAnalyzePs(st.code) : null,
    };
  }
  function parseDecl(h, a) {
    const list = [];
    for (let k = 0; k < h[a + 1]; k++) {
      const w0 = h[a + 2 + 2 * k], w1 = h[a + 3 + 2 * k];
      if ((w0 & 0xffff) === 0xff) break;
      list.push({ stream: w0 & 0xffff, offset: w0 >>> 16, type: w1 & 255, usage: (w1 >>> 16) & 255, index: w1 >>> 24 });
    }
    list.hash = objHash(JSON.stringify(list));
    return list;
  }

  const shObjCache = new Map(); // glslHash -> WebGLShader (shared across programs!)
  const progCache = new Map();  // progKey -> { pr, ready, failed, vcBytes, pcBytes, waiting: [] }
  const inFlightProgs = new Set();
  const deferQ = [];            // queued urgent live program builds
  const pcQueue = [];           // background seed prewarm queue
  const pcKnown = new Set();
  const pcShaders = new Map(), pcDecls = new Map();
  let pcScene = '', pcGuess = false, pcCpuHot = false;
  let compileMs = 0, bootCostMs = 0, bootHeld = false, firstFrame = !!onFirst, frameNo = 0;
  const BOOT_HOLD = opts.bootHold !== false;
  const DEFER_MAX = Math.max(2, opts.pipeCompileMax ?? (opts.perf ? 4 : 6));
  const GATE_MS = 1000;
  let gating = false, gateArmed = true, gateStartMs = 0;
  const notifySettle = msg => { try { opts.onSettle?.(msg); } catch {} };

  const pk = { present: 0, draws: 0, passes: 0, clears: 0, pipes: 0, shaders: 0, reads: 0, skipped: 0, parked: 0, lateSkip: 0, gate: 0, ms: 0, upms: 0, pipewait: 0 };
  const cumStats = { draws: 0, clears: 0, blits: 0, shaderCompiles: 0, progLinks: 0, progHits: 0, prewarmed: 0, skipped: 0, lateSkip: 0, parked: 0, gateHeldFrames: 0, gateReleases: 0, qBatches: 0, qCount: 0, rangeClamp: 0, instClamp: 0 };

  function getCompiledShader(isPs, glsl) {
    const key = (isPs ? 'p' : 'v') + objHash(glsl);
    let sh = shObjCache.get(key);
    if (sh) return sh;
    sh = gl.createShader(isPs ? gl.FRAGMENT_SHADER : gl.VERTEX_SHADER);
    gl.shaderSource(sh, glsl);
    gl.compileShader(sh);
    cumStats.shaderCompiles++;
    shObjCache.set(key, sh);
    return sh;
  }

  function finishProgram(entry) {
    inFlightProgs.delete(entry);
    const pr = entry.pr;
    const ok = gl.getProgramParameter(pr, gl.LINK_STATUS);
    const dt = performance.now() - entry.t0;
    compileMs += dt;
    if (firstFrame && entry.spec) bootCostMs += dt;
    if (!ok) {
      const vlog = gl.getShaderInfoLog(entry.vsh) || '', plog = gl.getShaderInfoLog(entry.psh) || '', llog = gl.getProgramInfoLog(pr) || '';
      if (errors++ < 20) report(`gpu_gl.js: link failed ${entry.key}: ${llog.slice(0, 140)} ${vlog.slice(0, 160)} ${plog.slice(0, 160)}`);
      gl.deleteProgram(pr);
      entry.pr = null;
      entry.failed = true;
    } else {
      gl.useProgram(pr);
      GS.prog = pr;
      const b0 = gl.getUniformBlockIndex(pr, 'VS'); if (b0 !== gl.INVALID_INDEX) gl.uniformBlockBinding(pr, b0, 0);
      const b1 = gl.getUniformBlockIndex(pr, 'PS'); if (b1 !== gl.INVALID_INDEX) gl.uniformBlockBinding(pr, b1, 1);
      const b2 = gl.getUniformBlockIndex(pr, 'Misc'); if (b2 !== gl.INVALID_INDEX) gl.uniformBlockBinding(pr, b2, 2);
      for (let i = 0; i < 16; i++) {
        const loc = gl.getUniformLocation(pr, 'x' + i);
        if (loc !== null) gl.uniform1i(loc, i);
      }
      entry.hasVsU = b0 !== gl.INVALID_INDEX;
      entry.hasPsU = b1 !== gl.INVALID_INDEX;
      entry.hasMiscU = b2 !== gl.INVALID_INDEX;
      entry.ready = true;
    }
    entry.vsh = entry.psh = null;
    for (const pe of entry.waiting) {
      pe.pr = entry.pr;
      pe.prog = entry;
      pe.late = false;
    }
    entry.waiting.length = 0;
  }

  function pollCompilingPrograms(maxFinish = 16) {
    if (!inFlightProgs.size) return;
    let done = 0;
    for (const entry of inFlightProgs) {
      if (done >= maxFinish) break;
      if (!extPar || gl.getProgramParameter(entry.pr, extPar.COMPLETION_STATUS_KHR)) {
        finishProgram(entry);
        done++;
      }
    }
    if (done) pumpCompiles();
  }

  function startProgramEntry(entry, vs, ps, attrs, posOnly) {
    const psMask = posOnly ? 0 : ps.voMask;
    const vsMask = posOnly ? 0 : (vs.voMask | psMask);
    const vsGlsl = wgslToGlsl(vs, attrs, vsMask, posOnly);
    const psGlsl = wgslToGlsl(ps, attrs, psMask, posOnly);
    const vsh = getCompiledShader(false, vsGlsl);
    const psh = getCompiledShader(true, psGlsl);
    const pr = gl.createProgram();
    gl.attachShader(pr, vsh);
    gl.attachShader(pr, psh);
    gl.linkProgram(pr);
    cumStats.progLinks++;
    entry.pr = pr; entry.vsh = vsh; entry.psh = psh; entry.t0 = performance.now();
    entry.vcBytes = Math.max(16, (vs.uCount || 1) * 16);
    entry.pcBytes = posOnly ? 0 : Math.max(16, (ps.uCount || 1) * 16);
    inFlightProgs.add(entry);
    // Without KHR_parallel_shader_compile, finish immediately to know status.
    if (!extPar) finishProgram(entry);
  }

  function pumpCompiles() {
    if (lost || stopped) return;
    // Urgent live programs first (up to DEFER_MAX in flight).
    while (deferQ.length && inFlightProgs.size < DEFER_MAX) {
      const job = deferQ.shift();
      if (job.entry.pr || job.entry.failed) continue;
      startProgramEntry(job.entry, job.vs, job.ps, job.attrs, job.posOnly);
    }
    // Background seed prewarm (paused if CPU hot, or before First Present once bootHold trips, or during urgent bursts).
    if (pcCpuHot || !extPar) return;
    if (firstFrame && BOOT_HOLD && (bootHeld || bootCostMs > 4)) { bootHeld = true; return; }
    const specCap = deferQ.length ? 0 : (firstFrame ? 2 : (pk.draws < 100 ? Math.max(2, DEFER_MAX) : 1));
    let started = 0;
    while (pcQueue.length && inFlightProgs.size < specCap && started < 2) {
      const item = pcQueue.shift();
      if (progCache.has(item.key)) continue;
      const entry = { key: item.key, pr: null, ready: false, failed: false, waiting: [], spec: true, vcBytes: 4096, pcBytes: 3584, hasVsU: false, hasPsU: false, hasMiscU: true };
      progCache.set(item.key, entry);
      startProgramEntry(entry, item.vs, item.ps, item.attrs, item.posOnly);
      cumStats.prewarmed++;
      started++;
    }
    if ((inFlightProgs.size || deferQ.length || pcQueue.length) && !pcTimer) {
      pcTimer = setTimeout(() => { pcTimer = 0; if (!lost && !stopped) { pollCompilingPrograms(16); pumpCompiles(); } }, 8);
    }
  }

  function resolveAttrs(vs, decl) {
    const attrs = new Array(16);
    let sig = '';
    for (let k = 0; k < 16; k++) {
      const u = vs.inputs[k];
      if (!u) continue;
      const e = decl.find(x => x.stream < 16 && x.usage === ((u >>> 8) & 255) && x.index === (u & 255));
      if (e) {
        attrs[k] = e;
        if (e.type === 4 || e.type === 13 || e.type === 14) sig += k + ':' + e.type + ',';
      } else {
        sig += k + ':m,';
      }
    }
    return { attrs, sig };
  }

  function makeProgKey(vs, ps, attrSig, posOnly) {
    return posOnly ? `P|${vs.hash}|${attrSig}` : `C|${vs.hash}|${ps.hash}|${attrSig}`;
  }

  function makePipe(h, a) {
    const id = h[a], rtgf = h[a + 1], dsgf = h[a + 2], wa = a + 4;
    const vs = shaders.get(h[wa + D_VS]), ps = shaders.get(h[wa + D_PS]), decl = decls.get(h[wa + D_DECL]);
    if (!vs || !ps || !decl) { pipeArr[id] = undefined; return; }
    if (h[wa + D_SRGBW]) note('srgbw', 'D3DRS_SRGBWRITEENABLE seen in live game');
    const { attrs, sig } = resolveAttrs(vs, decl);
    const cwrite = h[wa + D_CWRITE] & 15;
    const psem = ps.sem || (ps.sem = semAnalyzePs(ps.code));
    const canDropPs = !psem.hasFragDepth && (!psem.hasDiscard || !!psem.uniformDiscard);
    const posOnly = canDropPs && (rtgf === GF_NONE || cwrite === 0);
    const key = makeProgKey(vs, ps, sig, posOnly);

    // Pre-decode fixed-function state once for fast draw()
    const topo = GL_TOPO[h[wa + D_TOPO]] || gl.TRIANGLES;
    const lineish = h[wa + D_TOPO] <= 3;
    const zEn = !!(dsgf !== GPU_NODS && h[wa + D_ZEN]);
    const zWr = !!(zEn && h[wa + D_ZWRITE]);
    const zFn = zEn ? (gl.NEVER + h[wa + D_ZFUNC] - 1) : gl.ALWAYS;
    const cullMode = lineish ? 1 : h[wa + D_CULL];
    const blendEn = !!h[wa + D_BLEND];
    let bSrcC = gl.ONE, bDstC = gl.ZERO, bEqC = gl.FUNC_ADD, bSrcA = gl.ONE, bDstA = gl.ZERO, bEqA = gl.FUNC_ADD;
    if (blendEn) {
      const decB = (s, d, op) => {
        let sf = GL_BLEND[s] || gl.ONE, df = GL_BLEND[d] || gl.ZERO;
        if (s === 12) { sf = gl.SRC_ALPHA; df = gl.ONE_MINUS_SRC_ALPHA; }
        else if (s === 13) { sf = gl.ONE_MINUS_SRC_ALPHA; df = gl.SRC_ALPHA; }
        if (op >= 4) { sf = gl.ONE; df = gl.ONE; }
        return [sf, df, GL_EQ[op] || gl.FUNC_ADD];
      };
      [bSrcC, bDstC, bEqC] = decB(h[wa + D_SRCB], h[wa + D_DSTB], h[wa + D_BOP]);
      const k = h[wa + D_SEPA] ? D_SRCBA : D_SRCB;
      [bSrcA, bDstA, bEqA] = decB(h[wa + k], h[wa + k + 1], h[wa + k + 2]);
    }
    const stEn = !!(dsgf !== GPU_NODS && h[wa + D_STEN]);
    const stRMask = h[wa + D_SMASK] & 255, stWMask = h[wa + D_SWMASK] & 255;
    const stTwo = !!h[wa + D_TWOSIDED];
    const stFFn = gl.NEVER + (h[wa + D_SFUNC] || 8) - 1, stFF = GL_SOP[h[wa + D_SFAIL]] || gl.KEEP, stFZ = GL_SOP[h[wa + D_SZFAIL]] || gl.KEEP, stFP = GL_SOP[h[wa + D_SPASS]] || gl.KEEP;
    const stBFn = stTwo ? (gl.NEVER + (h[wa + D_CSFUNC] || 8) - 1) : stFFn;
    const stBF = stTwo ? (GL_SOP[h[wa + D_CSFAIL]] || gl.KEEP) : stFF;
    const stBZ = stTwo ? (GL_SOP[h[wa + D_CSZFAIL]] || gl.KEEP) : stFZ;
    const stBP = stTwo ? (GL_SOP[h[wa + D_CSPASS]] || gl.KEEP) : stFP;
    const stKey = stEn ? `${stFFn}/${stFF}/${stFZ}/${stFP}/${stBFn}/${stBF}/${stBZ}/${stBP}/${stRMask}` : '';
    const poSlope = lineish ? 0 : new Float32Array(h.buffer, h.byteOffset + (wa + D_SBIAS) * 4, 1)[0];

    // Pre-decode active vertex attributes list
    const attrList = [];
    let attrMask = 0, instanced = false;
    for (let k = 0; k < 16; k++) {
      const e = attrs[k];
      if (!e) continue;
      const sk = wa + D_STREAM + 4 * e.stream;
      const stride = h[sk + S_STRIDE], step = h[sk + S_STEP] ? 1 : 0;
      if (step) instanced = true;
      attrMask |= (1 << k);
      attrList.push({ loc: k, stream: e.stream, off: e.offset, comp: V_COMP[e.type], type: V_TYPE[e.type], norm: !!V_NORM[e.type], stride, step });
    }

    let entry = progCache.get(key);
    if (!entry) {
      entry = { key, pr: null, ready: false, failed: false, waiting: [], spec: false, vcBytes: 4096, pcBytes: 3584, hasVsU: false, hasPsU: false, hasMiscU: true };
      progCache.set(key, entry);
      if (inFlightProgs.size < DEFER_MAX) startProgramEntry(entry, vs, ps, attrs, posOnly);
      else deferQ.push({ entry, vs, ps, attrs, posOnly });
    } else if (entry.ready) {
      cumStats.progHits++;
    }

    const pe = {
      prog: entry, pr: entry.ready ? entry.pr : null, late: !entry.ready && !entry.failed,
      posOnly, uDiscard: posOnly ? psem.uniformDiscard : null, emptyBinds: posOnly,
      topo, zEn, zWr, zFn, cullMode, blendEn, bSrcC, bDstC, bEqC, bSrcA, bDstA, bEqA, cwrite,
      stEn, stRMask, stWMask, stFFn, stFF, stFZ, stFP, stBFn, stBF, stBZ, stBP, stKey, poSlope,
      attrList, attrMask, instanced,
    };
    if (pe.late) {
      entry.waiting.push(pe);
      pk.parked++; cumStats.parked++;
    }
    pipeArr[id] = pe;
    pk.pipes++;
  }

  // ---- Seed prewarm ingestion (reuses /out/pipe_seed.json & pipe_seed.<scene>.json) -------------------------
  const seedFull = opts.pipeSeed && !Array.isArray(opts.pipeSeed) ? opts.pipeSeed : null;
  const seedEntries = x => Array.isArray(x) ? x : (x ? Object.entries(x) : []);
  function ingestSeed(seed, front = false) {
    if (!seed) return 0;
    const hMap = new Map();
    for (const [h, sv] of seedEntries(seed.s)) {
      const st = shaderText(sv.code, !!sv.isPs);
      const inputs = Array.from(sv.inputs);
      const hh = shaderHash(!!sv.isPs, inputs, st.code);
      hMap.set(h, hh);
      if (!pcShaders.has(hh)) {
        pcShaders.set(hh, {
          isPs: !!sv.isPs, code: st.code, uCount: st.uCount, rel: st.rel, inputs,
          hash: hh, voMask: computeVoMask(st.code, !!sv.isPs), sem: sv.isPs ? semAnalyzePs(st.code) : null,
        });
      }
    }
    for (const [h, dv] of seedEntries(seed.d)) if (!pcDecls.has(h)) pcDecls.set(h, dv);
    const added = [];
    for (const [, v0] of seed.p || []) {
      const vs = pcShaders.get(hMap.get(v0.vs) || v0.vs), ps = pcShaders.get(hMap.get(v0.ps) || v0.ps), dl = pcDecls.get(v0.decl);
      if (!vs || !ps || !dl) continue;
      const w = v0.w, rtgf = w[0], cwrite = w[3 + D_CWRITE] & 15;
      const canDropPs = !ps.sem.hasFragDepth && (!ps.sem.hasDiscard || !!ps.sem.uniformDiscard);
      const posOnly = canDropPs && (rtgf === GF_NONE || cwrite === 0);
      const { attrs, sig } = resolveAttrs(vs, dl);
      const key = makeProgKey(vs, ps, sig, posOnly);
      if (pcKnown.has(key) || progCache.has(key)) continue;
      pcKnown.add(key);
      added.push({ key, vs, ps, attrs, posOnly });
    }
    if (front) pcQueue.unshift(...added);
    else pcQueue.push(...added);
    return added.length;
  }
  if (seedFull) {
    const n = ingestSeed(seedFull, false);
    if (n) report(`gpu_gl.js: seeded ${n} unique WebGL2 programs from pipe_seed (${(seedFull.p || []).length} WebGPU pipes)`);
  }
  async function setScene(name, guess = false) {
    if (lost || stopped || !opts.sceneSeed || !seedFull?.scenes || (guess && pcScene)) return -1;
    if (name === pcScene) { if (!guess) pcGuess = false; return -1; }
    if (!seedFull.scenes.includes(name)) return -1;
    pcScene = name; pcGuess = guess;
    try {
      const r = await fetch(`${opts.sceneSeed}.${name}.json`);
      if (!r.ok || lost || stopped || name !== pcScene) return -1;
      const n = ingestSeed(await r.json(), true);
      if (n) report(`gpu_gl.js: scene ${name}: queued ${n} WebGL2 programs`);
      pumpCompiles();
      return n;
    } catch { return -1; }
  }
  const guessScene = () => { if (opts.sceneGuess) setScene(opts.sceneGuess, true); };

  // ---- Occlusion queries (native WebGL2 ANY_SAMPLES_PASSED_CONSERVATIVE + 1-fence batch drain) --------------
  const useGlQueries = !IS_WEBKIT && typeof gl.createQuery === 'function' && opts.glQueries !== false;
  const qById = new Map(), qOpen = [], qPool = [];
  let qBatchGl = []; // GL queries ended in current packet before flush
  const allocGlQ = () => qPool.length ? qPool.pop() : gl.createQuery();
  const bumpQueries = (n = 1) => { if (lost) return; Atomics.add(M.HEAP32, box + B_QUERIES, n); ringNotify(M.HEAP32, box, B_QUERIES); };
  let qOpenActive = null; // currently open WebGLQuery (only 1 active at a time)
  let qBatchUsedTarget = false;

  function flushQueryBatch() {
    if (!qPending.length) return;
    const ends = qPending.splice(0);
    const glqs = qBatchGl.splice(0);
    if (!useGlQueries || !glqs.length) {
      // Event-only or queries disabled: flush and answer immediately.
      if (ends.some(e => e.kind === 1)) {
        for (const e of ends) if (e.kind === 1) writeGuest32(e.ptr, 1024);
      }
      bumpQueries(ends.length);
      return;
    }
    const sync = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
    gl.flush();
    qLiveBatches.push({ sync, glqs, ends, t0: performance.now() });
    cumStats.qBatches++; cumStats.qCount += glqs.length;
    scheduleQueryPoll();
  }

  function pollQueries(force = false) {
    if (lost || !qLiveBatches.length) return;
    while (qLiveBatches.length) {
      const b = qLiveBatches[0];
      let ready = force;
      if (!ready) {
        const st = gl.getSyncParameter(b.sync, gl.SYNC_STATUS);
        ready = st === gl.SIGNALED;
        if (!ready && performance.now() - b.t0 > 120) ready = true; // bounded wait safety
      }
      if (!ready) break;
      qLiveBatches.shift();
      gl.deleteSync(b.sync);
      const counts = new Map();
      for (const item of b.glqs) {
        let passed = 1;
        try {
          if (gl.getQueryParameter(item.glq, gl.QUERY_RESULT_AVAILABLE)) {
            passed = gl.getQueryParameter(item.glq, gl.QUERY_RESULT) ? 1024 : 0;
          } else {
            passed = 1024;
          }
        } catch { passed = 1024; }
        counts.set(item.glq, passed);
        if (qPool.length < 512) qPool.push(item.glq);
        else gl.deleteQuery(item.glq);
      }
      for (const e of b.ends) {
        if (e.kind === 1) {
          let sum = e.baseSum;
          for (const gq of e.glqs) sum += (counts.get(gq) || 0);
          writeGuest32(e.ptr, Math.min(sum >>> 0, 0xfffffffe));
        }
      }
      bumpQueries(b.ends.length);
    }
    if (qLiveBatches.length) scheduleQueryPoll();
  }
  function scheduleQueryPoll() {
    if (qPollTimer || lost || stopped) return;
    qPollTimer = setTimeout(() => { qPollTimer = 0; pollQueries(false); }, 2);
  }

  function queryCmd(h, a) {
    const id = h[a], op = h[a + 1], ptr = h[a + 2];
    if (op === 0) {
      let q = qById.get(id);
      if (q) { q.glqs.length = 0; q.sum = 0; }
      else { q = { id, glqs: [], sum: 0 }; qById.set(id, q); }
      qOpen.push(q);
    } else if (op === 1) {
      const q = qById.get(id) || { id, glqs: [], sum: 0 };
      if (qOpen.length && qOpen[qOpen.length - 1] === q) qOpen.pop();
      else { const idx = qOpen.indexOf(q); if (idx >= 0) qOpen.splice(idx, 1); }
      if (ptr) qPending.push({ kind: 1, glqs: q.glqs.slice(), baseSum: q.sum, ptr });
      else qPending.push({ kind: 2 });
      q.glqs.length = 0; q.sum = 0;
    } else {
      qPending.push({ kind: 2 });
    }
  }

  // ---- Draw, Clear, Blit, Read, Buffer, Free ----------------------------------------------------------------
  const streamBuf = new Array(16), streamOff = new Int32Array(16), streamSz = new Int32Array(16);
  let curUniBase = 0, lastQTarget = null;

  function draw(h, f32, a) {
    const pe = pipeArr[h[a + X_PIPE]];
    if (!pe) { pk.skipped++; cumStats.skipped++; return; }
    if (!pe.pr) {
      if (pe.late) {
        if (pe.prog.pr && extPar && gl.getProgramParameter(pe.prog.pr, extPar.COMPLETION_STATUS_KHR)) finishProgram(pe.prog);
        if (!pe.pr) { pk.lateSkip++; cumStats.lateSkip++; pk.skipped++; cumStats.skipped++; return; }
      } else { pk.skipped++; cumStats.skipped++; return; }
    }
    if (pe.uDiscard && semEvalUniformDiscard(pe.uDiscard, f32, curUniBase, h[a + X_UP])) return;

    const rtId = h[a + X_RT], rtl = h[a + X_RTL], dsId = h[a + X_DS];
    if (qPending.length && !qOpen.length && qBatchUsedTarget) {
      const tk = rtId + '/' + dsId;
      if (tk !== lastQTarget) { flushQueryBatch(); qBatchUsedTarget = false; }
    }
    const fboRec = getFbo(rtId, dsId, rtl);
    if (GS.fbo !== fboRec.fbo) { gl.bindFramebuffer(gl.FRAMEBUFFER, fboRec.fbo); GS.fbo = fboRec.fbo; pk.passes++; }

    if (GS.prog !== pe.pr) { gl.useProgram(pe.pr); GS.prog = pe.pr; }

    // Viewport & depthRange (clamped to FBO dimensions, matching web/gpu.js)
    const W = fboRec.w || 1, H = fboRec.h || 1;
    const vx = Math.min(h[a + X_VP], W - 1), vy = Math.min(h[a + X_VP + 1], H - 1);
    const vw = Math.max(1, Math.min(h[a + X_VP + 2], W - vx)), vh = Math.max(1, Math.min(h[a + X_VP + 3], H - vy));
    if (GS.vpX !== vx || GS.vpY !== vy || GS.vpW !== vw || GS.vpH !== vh) {
      gl.viewport(vx, vy, vw, vh); GS.vpX = vx; GS.vpY = vy; GS.vpW = vw; GS.vpH = vh;
    }
    const zmin = Math.min(Math.max(f32[a + X_VP + 4], 0), 1), zmax = Math.max(zmin, Math.min(Math.max(f32[a + X_VP + 5], 0), 1));
    if (GS.zMin !== zmin || GS.zMax !== zmax) { gl.depthRange(zmin, zmax); GS.zMin = zmin; GS.zMax = zmax; }

    // Scissor
    const sx0 = Math.min(h[a + X_SC], W), sy0 = Math.min(h[a + X_SC + 1], H);
    const sw = Math.max(0, Math.min(h[a + X_SC + 2], W) - sx0), sh = Math.max(0, Math.min(h[a + X_SC + 3], H) - sy0);
    setCap(gl.SCISSOR_TEST, 'scOn', true);
    if (GS.scX !== sx0 || GS.scY !== sy0 || GS.scW !== sw || GS.scH !== sh) {
      gl.scissor(sx0, sy0, sw, sh); GS.scX = sx0; GS.scY = sy0; GS.scW = sw; GS.scH = sh;
    }

    // Fixed-function state (diffed)
    const zEn = !!(dsId && pe.zEn);
    setCap(gl.DEPTH_TEST, 'zEn', zEn);
    const zWr = zEn && pe.zWr ? 1 : 0;
    if (GS.zWr !== zWr) { gl.depthMask(!!zWr); GS.zWr = zWr; }
    if (zEn && GS.zFn !== pe.zFn) { gl.depthFunc(pe.zFn); GS.zFn = pe.zFn; }

    const cullEn = pe.cullMode > 1;
    setCap(gl.CULL_FACE, 'cullEn', cullEn);
    if (cullEn) {
      const cf = pe.cullMode === 2 ? gl.FRONT : gl.BACK;
      if (GS.cullFace !== cf) { gl.cullFace(cf); GS.cullFace = cf; }
    }

    setCap(gl.BLEND, 'blendEn', pe.blendEn);
    if (pe.blendEn) {
      if (GS.bSrcC !== pe.bSrcC || GS.bDstC !== pe.bDstC || GS.bSrcA !== pe.bSrcA || GS.bDstA !== pe.bDstA) {
        gl.blendFuncSeparate(pe.bSrcC, pe.bDstC, pe.bSrcA, pe.bDstA);
        GS.bSrcC = pe.bSrcC; GS.bDstC = pe.bDstC; GS.bSrcA = pe.bSrcA; GS.bDstA = pe.bDstA;
      }
      if (GS.bEqC !== pe.bEqC || GS.bEqA !== pe.bEqA) {
        gl.blendEquationSeparate(pe.bEqC, pe.bEqA); GS.bEqC = pe.bEqC; GS.bEqA = pe.bEqA;
      }
      const bf = h[a + X_BF];
      if (GS.bf !== bf) {
        gl.blendColor(((bf >>> 16) & 255) / 255, ((bf >>> 8) & 255) / 255, (bf & 255) / 255, (bf >>> 24) / 255);
        GS.bf = bf;
      }
    }

    if (GS.cMask !== pe.cwrite) {
      const m = pe.cwrite;
      gl.colorMask(!!(m & 1), !!(m & 2), !!(m & 4), !!(m & 8));
      GS.cMask = m;
    }

    const stEn = !!(dsId && pe.stEn);
    setCap(gl.STENCIL_TEST, 'stEn', stEn);
    if (stEn) {
      if (GS.stWMask !== pe.stWMask) { gl.stencilMask(pe.stWMask); GS.stWMask = pe.stWMask; }
      const sref = h[a + X_SREF] & 255;
      if (GS.stRef !== sref || GS.stKey !== pe.stKey) {
        gl.stencilFuncSeparate(gl.FRONT, pe.stFFn, sref, pe.stRMask);
        gl.stencilFuncSeparate(gl.BACK, pe.stBFn, sref, pe.stRMask);
        if (GS.stKey !== pe.stKey) {
          gl.stencilOpSeparate(gl.FRONT, pe.stFF, pe.stFZ, pe.stFP);
          gl.stencilOpSeparate(gl.BACK, pe.stBF, pe.stBZ, pe.stBP);
          GS.stKey = pe.stKey;
        }
        GS.stRef = sref;
      }
    }

    const poEn = pe.poSlope !== 0;
    setCap(gl.POLYGON_OFFSET_FILL, 'poEn', poEn);
    if (poEn && GS.poSlope !== pe.poSlope) { gl.polygonOffset(pe.poSlope, 0); GS.poSlope = pe.poSlope; }

    // UBOs (only bind what the program uses, with exact block size <= ucap - off)
    const prog = pe.prog;
    if (prog.hasVsU) {
      const uv = h[a + X_UV] === 0xffffffff ? 0 : h[a + X_UV], sz = prog.vcBytes;
      if (GS.ub0 !== uv || GS.ub0Sz !== sz) { gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, ubuf, uv, sz); GS.ub0 = uv; GS.ub0Sz = sz; }
    }
    if (prog.hasPsU) {
      const up = h[a + X_UP] === 0xffffffff ? 0 : h[a + X_UP], sz = prog.pcBytes;
      if (GS.ub1 !== up || GS.ub1Sz !== sz) { gl.bindBufferRange(gl.UNIFORM_BUFFER, 1, ubuf, up, sz); GS.ub1 = up; GS.ub1Sz = sz; }
    }
    if (prog.hasMiscU) {
      const um = h[a + X_UM] === 0xffffffff ? 0 : h[a + X_UM];
      if (GS.ub2 !== um) { gl.bindBufferRange(gl.UNIFORM_BUFFER, 2, ubuf, um, GPU_UM_BYTES); GS.ub2 = um; }
    }

    // Textures & samplers (diffed per texture unit)
    const bid = pe.emptyBinds ? 0 : h[a + X_BINDS];
    if (bid) {
      const bl = bindArr[bid];
      if (bl) {
        for (let i = 0; i < bl.length; i++) {
          const t = bl[i], u = t.s;
          if (GS.texUnit[u] !== t.tex) {
            gl.activeTexture(gl.TEXTURE0 + u);
            gl.bindTexture(t.target, t.tex);
            GS.texUnit[u] = t.tex;
          }
          if (GS.sampUnit[u] !== t.samp) {
            gl.bindSampler(u, t.samp);
            GS.sampUnit[u] = t.samp;
          }
        }
      }
    }

    // Vertex streams
    for (let j = a + X_STREAM, i = 0, mask = h[a + X_SMASK]; mask; i++, mask >>>= 1) {
      if (mask & 1) {
        const id = h[j];
        if (id) {
          const b = bufs.get(id);
          if (!b) { pk.skipped++; return; }
          streamBuf[i] = b.obj; streamSz[i] = b.size;
        } else { streamBuf[i] = vbuf; streamSz[i] = vcap; }
        streamOff[i] = h[j + 1];
        j += 2;
      }
    }

    let n = h[a + X_COUNT], first = h[a + X_FIRST], baseV = h[a + X_BASEV] | 0, ninst = Math.max(1, h[a + X_NINST]);
    const ifmt = h[a + X_IFMT];
    let ibObj = null, ibSz = icap;
    if (ifmt) {
      const ibId = h[a + X_IB];
      if (ibId) { const b = bufs.get(ibId); if (!b) { pk.skipped++; return; } ibObj = b.obj; ibSz = b.size; }
      else ibObj = ibuf;
      const w = ifmt === 1 ? 2 : 4;
      const room = Math.floor(ibSz / w) - ((h[a + X_IOFF] / w) | 0) - first;
      if (room < n) {
        cumStats.rangeClamp++;
        if (room <= 0) { pk.skipped++; return; }
        n = room;
      }
    }

    // Enable/disable only changed attribute bits
    const wantMask = pe.attrMask, diffMask = GS.attrMask ^ wantMask;
    if (diffMask) {
      for (let m = diffMask; m; ) {
        const bit = m & -m, loc = 31 - Math.clz32(bit);
        m ^= bit;
        if (wantMask & bit) gl.enableVertexAttribArray(loc);
        else { gl.disableVertexAttribArray(loc); GS.attrKey[loc] = ''; }
      }
      GS.attrMask = wantMask;
    }

    // Bind vertex attributes (folding positive baseV into non-instanced offsets when baseVertex ext absent)
    const foldBaseV = (!extBvi && ifmt && baseV !== 0) ? baseV : 0;
    const al = pe.attrList;
    let curAb = null;
    for (let i = 0; i < al.length; i++) {
      const e = al[i], loc = e.loc, buf = streamBuf[e.stream];
      if (!buf) { pk.skipped++; return; }
      const byteOff = streamOff[e.stream] + e.off + (e.step ? 0 : foldBaseV * e.stride);
      if (byteOff < 0 || byteOff > streamSz[e.stream]) {
        cumStats.rangeClamp++;
        pk.skipped++; return;
      }
      if (e.step && e.stride > 0) {
        const fit = Math.floor((streamSz[e.stream] - byteOff) / e.stride);
        if (fit < ninst) { ninst = fit; cumStats.instClamp++; if (ninst <= 0) { pk.skipped++; return; } }
      }
      if (!ifmt && !e.step && e.stride > 0) {
        const room = Math.ceil((streamSz[e.stream] - byteOff) / e.stride) - first;
        if (room < n) { cumStats.rangeClamp++; if (room <= 0) { pk.skipped++; return; } n = room; }
      }
      if (GS.attrDiv[loc] !== e.step) { gl.vertexAttribDivisor(loc, e.step); GS.attrDiv[loc] = e.step; }
      const ak = `${e.comp}/${e.type}/${e.norm}/${e.stride}/${byteOff}`;
      if (GS.attrBuf[loc] !== buf || GS.attrKey[loc] !== ak) {
        if (curAb !== buf) { gl.bindBuffer(gl.ARRAY_BUFFER, buf); curAb = buf; }
        gl.vertexAttribPointer(loc, e.comp, e.type, e.norm, e.stride, byteOff);
        GS.attrBuf[loc] = buf; GS.attrKey[loc] = ak;
      }
    }

    // Occlusion query wrap
    const q = qOpen.length ? qOpen[qOpen.length - 1] : null;
    let glq = null;
    if (q && useGlQueries) {
      glq = allocGlQ();
      gl.beginQuery(gl.ANY_SAMPLES_PASSED_CONSERVATIVE, glq);
      q.glqs.push(glq);
      qBatchGl.push({ glq });
      qBatchUsedTarget = true;
      lastQTarget = rtId + '/' + dsId;
    }

    if (ifmt) {
      if (GS.ib !== ibObj) { gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibObj); GS.ib = ibObj; }
      const glIt = ifmt === 1 ? gl.UNSIGNED_SHORT : gl.UNSIGNED_INT;
      const ioff = h[a + X_IOFF] + first * (ifmt === 1 ? 2 : 4);
      if (extBvi && baseV !== 0) extBvi.drawElementsInstancedBaseVertexBaseInstanceWEBGL(pe.topo, n, glIt, ioff, ninst, baseV, 0);
      else if (ninst > 1) gl.drawElementsInstanced(pe.topo, n, glIt, ioff, ninst);
      else gl.drawElements(pe.topo, n, glIt, ioff);
    } else {
      if (ninst > 1) gl.drawArraysInstanced(pe.topo, first, n, ninst);
      else gl.drawArrays(pe.topo, first, n);
    }

    if (glq) gl.endQuery(gl.ANY_SAMPLES_PASSED_CONSERVATIVE);
    pk.draws++; cumStats.draws++;
  }

  function clearCmd(h, f32, a) {
    const rtId = h[a], dsId = h[a + 1], flags = h[a + 2], lvl = h[a + 10];
    const rt = rtId ? res.get(rtId) : null, ds = dsId ? res.get(dsId) : null;
    const doC = !!((flags & 1) && rt && rt.tex), doZ = !!((flags & 2) && ds), doS = !!((flags & 4) && ds);
    if (!doC && !doZ && !doS) return;
    pk.clears++; cumStats.clears++;
    const fboRec = getFbo(doC ? rtId : 0, (doZ || doS) ? dsId : 0, doC ? lvl : 0);
    if (GS.fbo !== fboRec.fbo) { gl.bindFramebuffer(gl.FRAMEBUFFER, fboRec.fbo); GS.fbo = fboRec.fbo; }
    const W = fboRec.w || 1, H = fboRec.h || 1;
    const sx0 = Math.min(h[a + 6], W), sy0 = Math.min(h[a + 7], H);
    const sw = Math.max(0, Math.min(h[a + 8], W) - sx0), sh = Math.max(0, Math.min(h[a + 9], H) - sy0);
    setCap(gl.SCISSOR_TEST, 'scOn', true);
    if (GS.scX !== sx0 || GS.scY !== sy0 || GS.scW !== sw || GS.scH !== sh) {
      gl.scissor(sx0, sy0, sw, sh); GS.scX = sx0; GS.scY = sy0; GS.scW = sw; GS.scH = sh;
    }
    let mask = 0;
    if (doC) {
      if (GS.cMask !== 15) { gl.colorMask(true, true, true, true); GS.cMask = 15; }
      const c = h[a + 3];
      gl.clearColor(((c >>> 16) & 255) / 255, ((c >>> 8) & 255) / 255, (c & 255) / 255, (c >>> 24) / 255);
      mask |= gl.COLOR_BUFFER_BIT;
    }
    if (doZ) {
      if (GS.zWr !== 1) { gl.depthMask(true); GS.zWr = 1; }
      gl.clearDepth(f32[a + 4]);
      mask |= gl.DEPTH_BUFFER_BIT;
    }
    if (doS) {
      if (GS.stWMask !== 0xff) { gl.stencilMask(0xff); GS.stWMask = 0xff; }
      gl.clearStencil(h[a + 5] & 255);
      mask |= gl.STENCIL_BUFFER_BIT;
    }
    gl.clear(mask);
  }

  function blitCmd(h, a) {
    const sId = h[a], sl = h[a + 1], sx0 = h[a + 2], sy0 = h[a + 3], sx1 = h[a + 4], sy1 = h[a + 5];
    const dId = h[a + 6], dl = h[a + 7], dx0 = h[a + 8], dy0 = h[a + 9], dx1 = h[a + 10], dy1 = h[a + 11], filt = h[a + 12];
    const s = res.get(sId), d = res.get(dId);
    if (!s || !d || !s.tex || !d.tex) return;
    cumStats.blits++;
    const sameSize = (sx1 - sx0) === (dx1 - dx0) && (sy1 - sy0) === (dy1 - dy0);
    const canFastBlit = s !== d && (s.depth === d.depth) && (s.depth ? sameSize : (s.intFmt === d.intFmt && (!GF_F32[s.gf] || extFlin || filt < 2)));
    if (canFastBlit) {
      const sf = getFbo(s.depth ? 0 : sId, s.depth ? sId : 0, sl);
      const df = getFbo(d.depth ? 0 : dId, d.depth ? dId : 0, dl);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, sf.fbo);
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, df.fbo);
      GS.fbo = undefined;
      setCap(gl.SCISSOR_TEST, 'scOn', false);
      gl.blitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1,
        s.depth ? gl.DEPTH_BUFFER_BIT : gl.COLOR_BUFFER_BIT,
        (!s.depth && filt >= 2) ? gl.LINEAR : gl.NEAREST);
      return;
    }
    if (s === d) { note('selfblit', 'StretchRect within one surface skipped'); return; }
    // Shader blit fallback for format conversion / scaled depth / non-filterable float.
    const df = getFbo(d.depth ? 0 : dId, d.depth ? dId : 0, dl);
    gl.bindFramebuffer(gl.FRAMEBUFFER, df.fbo);
    gl.bindVertexArray(emptyVao);
    const pr = s.depth ? blitDepthProg : blitProg;
    gl.useProgram(pr);
    const sw = lvlW(s, sl), sh = lvlH(s, sl);
    gl.uniform4f(s.depth ? blitDepthRectLoc : blitRectLoc, sx0 / sw, sy0 / sh, (sx1 - sx0) / sw, (sy1 - sy0) / sh);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(s.glTarget, s.tex);
    gl.bindSampler(0, (!s.depth && filt >= 2 && (!GF_F32[s.gf] || extFlin)) ? linearSampler : nearestSampler);
    gl.viewport(dx0, dy0, dx1 - dx0, dy1 - dy0);
    gl.disable(gl.SCISSOR_TEST);
    gl.disable(gl.BLEND); gl.disable(gl.CULL_FACE); gl.disable(gl.STENCIL_TEST); gl.disable(gl.POLYGON_OFFSET_FILL);
    if (s.depth) { gl.enable(gl.DEPTH_TEST); gl.depthFunc(gl.ALWAYS); gl.depthMask(true); }
    else { gl.disable(gl.DEPTH_TEST); gl.depthMask(false); gl.colorMask(true, true, true, true); }
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.bindVertexArray(mainVao);
    resetGlState();
  }

  function readCmd(h, a) {
    const id = h[a], level = h[a + 1], layer = h[a + 2], w = h[a + 3], th = h[a + 4], pitch = h[a + 5], dst = h[a + 6];
    const bump = () => { if (lost) return; Atomics.add(M.HEAP32, box + B_READS, 1); ringNotify(M.HEAP32, box, B_READS); };
    views();
    const vb = bufs.get(id);
    if (vb) {
      pk.reads++;
      if (ownStore && ownStore.readBuf(id, w, th, M.HEAPU8, dst)) { bump(); return; }
      const tmp = new Uint8Array(th);
      gl.bindBuffer(vb.target, vb.obj);
      gl.getBufferSubData(vb.target, w, tmp, 0, th);
      if (vb.target === gl.ELEMENT_ARRAY_BUFFER) GS.ib = vb.obj;
      views();
      M.HEAPU8.set(tmp, dst);
      bump();
      return;
    }
    const img = res.get(id);
    if (ownStore && img && ownStore.readTex(id, level, layer, th, pitch, M.HEAPU8, dst)) { pk.reads++; bump(); return; }
    if (!img || !img.tex || img.depth || img.bc) { note('read', 'readback of unsupported image ' + (img?.gf ?? '?')); bump(); return; }
    pk.reads++;
    const fboRec = getFbo(id, 0, (layer << 8) | level);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, fboRec.fbo);
    const fd = GL_FMT[img.gf], rf = fd[5], rt = fd[6], bpt = fd[3];
    let tmp;
    if (rt === gl.FLOAT) tmp = new Float32Array(w * th * (rf === gl.RED ? 1 : rf === gl.RG ? 2 : 4));
    else if (rt === gl.HALF_FLOAT) tmp = new Uint16Array(w * th * (rf === gl.RED ? 1 : rf === gl.RG ? 2 : 4));
    else if (rt === gl.UNSIGNED_INT_2_10_10_10_REV) tmp = new Uint32Array(w * th);
    else if (rt === gl.BYTE) tmp = new Int8Array(w * th * 4);
    else tmp = new Uint8Array(w * th * 4);
    gl.pixelStorei(gl.PACK_ALIGNMENT, 1);
    gl.readPixels(0, 0, w, th, rf, rt, tmp);
    const u8 = new Uint8Array(tmp.buffer, tmp.byteOffset, tmp.byteLength);
    if (img.gf === GF_BGRA8) for (let i = 0; i < u8.length; i += 4) { const t = u8[i]; u8[i] = u8[i + 2]; u8[i + 2] = t; }
    views();
    const rowB = w * bpt;
    if (dst + pitch * (th - 1) + rowB <= M.HEAPU8.length) {
      for (let r = 0; r < th; r++) M.HEAPU8.set(u8.subarray(r * rowB, r * rowB + rowB), dst + r * pitch);
    }
    bump();
  }

  function bufData(h, u8, blob, a) {
    const b = bufs.get(h[a]);
    if (!b) return;
    const off = h[a + 1], n = h[a + 2], boff = h[a + 3], flags = h[a + 4];
    if (!n) return;
    gl.bindBuffer(b.target, b.obj);
    if (b.target === gl.ELEMENT_ARRAY_BUFFER) GS.ib = b.obj;
    if ((flags & 0x2000) && off === 0 && n === b.size) gl.bufferData(b.target, b.size, gl.DYNAMIC_DRAW);
    const ns = nonSab(u8, blob + boff, n);
    if (ns) gl.bufferSubData(b.target, off, ns);
    else gl.bufferSubData(b.target, off, u8, blob + boff, n);
  }

  function uploadArenas(s) {
    const h = M.HEAPU32, u8 = M.HEAPU8;
    const vtx = h[s + 2], nvtx = (h[s + 3] + 3) & ~3;
    const idx = h[s + 4], nidx = (h[s + 5] + 3) & ~3;
    const uni = h[s + 6], nuni = h[s + 7];
    if (nvtx) {
      gl.bindBuffer(gl.ARRAY_BUFFER, vbuf);
      if (nvtx > vcap) { vcap = Math.max(nvtx, vcap * 2, 1 << 20); gl.bufferData(gl.ARRAY_BUFFER, vcap, gl.STREAM_DRAW); }
      const ns = nonSab(u8, vtx, nvtx);
      if (ns) gl.bufferSubData(gl.ARRAY_BUFFER, 0, ns);
      else gl.bufferSubData(gl.ARRAY_BUFFER, 0, u8, vtx, nvtx);
    }
    if (nidx) {
      gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ibuf); GS.ib = ibuf;
      if (nidx > icap) { icap = Math.max(nidx, icap * 2, 1 << 20); gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, icap, gl.STREAM_DRAW); }
      const ns = nonSab(u8, idx, nidx);
      if (ns) gl.bufferSubData(gl.ELEMENT_ARRAY_BUFFER, 0, ns);
      else gl.bufferSubData(gl.ELEMENT_ARRAY_BUFFER, 0, u8, idx, nidx);
    }
    if (nuni) {
      const need = nuni + GPU_VC_BYTES;
      gl.bindBuffer(gl.UNIFORM_BUFFER, ubuf);
      if (need > ucap) { ucap = Math.max(need, ucap * 2, 1 << 20); gl.bufferData(gl.UNIFORM_BUFFER, ucap, gl.STREAM_DRAW); }
      const ns = nonSab(u8, uni, nuni);
      if (ns) gl.bufferSubData(gl.UNIFORM_BUFFER, 0, ns);
      else gl.bufferSubData(gl.UNIFORM_BUFFER, 0, u8, uni, nuni);
      GS.ub0 = GS.ub1 = GS.ub2 = -1;
    }
  }

  function freeObj(id) {
    const img = res.get(id);
    if (img) {
      dropFbosFor(id);
      if (img.tex) {
        for (let u = 0; u < 16; u++) if (GS.texUnit[u] === img.tex) GS.texUnit[u] = null;
        gl.deleteTexture(img.tex);
      }
      if (img.sized) { for (const s of img.sized.values()) gl.deleteTexture(s.tex); img.sized.clear(); }
      res.delete(id);
    }
    const b = bufs.get(id);
    if (b) {
      if (GS.ib === b.obj) GS.ib = null;
      for (let i = 0; i < 16; i++) if (GS.attrBuf[i] === b.obj) { GS.attrBuf[i] = null; GS.attrKey[i] = ''; }
      gl.deleteBuffer(b.obj);
      bufs.delete(id);
    }
    shaders.delete(id);
    decls.delete(id);
    const q = qById.get(id);
    if (q) { const qi = qOpen.indexOf(q); if (qi >= 0) qOpen.splice(qi, 1); qById.delete(id); }
  }

  function ownIndex(h, a) {
    const kind = h[a + 3];
    if (kind === 2) ownStore.clear();
    else if (kind === 3) Atomics.store(M.HEAP32, h[a + 2] >>> 2, ownStore.adopt(h[a]) ? 1 : 2);
    else if (kind === 4) ownStore.mark(h[a]);
  }
  function ownRestore(h, a) {
    if (!ownStore) return;
    const id = h[a], level = h[a + 1], layer = h[a + 2], kind = h[a + 3];
    if (kind >= 2) { ownIndex(h, a); return; }
    if (kind === 1) {
      const b = bufs.get(id);
      if (!b) return;
      ownStore.restoreBuf(id, (src, len) => {
        gl.bindBuffer(b.target, b.obj);
        if (b.target === gl.ELEMENT_ARRAY_BUFFER) GS.ib = b.obj;
        gl.bufferSubData(b.target, 0, src, 0, len);
      });
    } else {
      const img = res.get(id);
      if (!img || !img.tex || level >= img.levels) return;
      ownStore.restoreTex(id, level, layer, (src, w, th, bpr, len) => {
        uploadTexBytes(img, level, layer, 0, 0, w, th, 1, bpr, src, 0, len);
      });
    }
  }

  // ---- Canvas sizing, pacing (RN_PACE) & present ------------------------------------------------------------
  const paceSab = opts.paceSab || null;
  const paceIv = paceSab ? new Float32Array(paceSab, 0, 1024) : new Float32Array(1024);
  const paceHdr = paceSab ? new Int32Array(paceSab, 4096, 4) : null;
  const prevPace = !paceHdr && opts.restore ? globalThis.RN_PACE : null;
  const RN_PACE = globalThis.RN_PACE = { shown: paceHdr ? paceHdr[1] : (prevPace?.shown || 0), iv: prevPace?.iv || paceIv, n: paceHdr ? paceHdr[0] : (prevPace?.n || 0), last: prevPace?.last || 0 };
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

  const MAX_CANVAS_W = 1920, MAX_CANVAS_H = 1080;
  let lastGameW = 0, lastGameH = 0, extCanvasW = 0, extCanvasH = 0, lastPresentRt = null;
  function clampCanvasDims(pw, ph, capW, capH) {
    const mw = Math.min(maxTexDim, MAX_CANVAS_W, capW > 0 ? capW : MAX_CANVAS_W);
    const mh = Math.min(maxTexDim, MAX_CANVAS_H, capH > 0 ? capH : MAX_CANVAS_H);
    if (pw > mw || ph > mh) { const s = Math.min(mw / pw, mh / ph); pw = Math.max(1, Math.round(pw * s)); ph = Math.max(1, Math.round(ph * s)); }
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
    if (extCanvasW && extCanvasH) { pw = extCanvasW; ph = extCanvasH; }
    else if (typeof window !== 'undefined' && typeof canvas.getBoundingClientRect === 'function') {
      const r = canvas.getBoundingClientRect();
      if (r.width > 0 && r.height > 0) { const dpr = Math.min(window.devicePixelRatio || 1, 2); pw = Math.max(1, Math.round(r.width * dpr)); ph = Math.max(1, Math.round(r.height * dpr)); }
    }
    [pw, ph] = clampCanvasDims(pw, ph, w, th);
    if (canvas.width !== pw || canvas.height !== ph) { canvas.width = pw; canvas.height = ph; }
  }

  const shown = () => { if (lost) return; Atomics.add(M.HEAP32, box + B_SHOWN, 1); ringNotify(M.HEAP32, box, B_SHOWN); };
  const presentMode = opts.present || 'paced';
  let paceCap = 0;
  const paceDiv = (hz, cap = paceCap || opts.fps) => cap > 0 ? Math.max(1, (cap <= 30 ? Math.ceil : Math.round)(hz / cap)) : 1;
  let period = 1000 / (opts.hz || 60), step = period * paceDiv(opts.hz || 60), vsyncT = 0, paceDue = 0, paceRel = 0, pacePres = 0;
  const paceDues = [];
  const paceRun = (nowArg, fromRaf) => {
    if (lost || stopped) return;
    const now = nowArg || performance.now();
    const tol = fromRaf ? 2.5 : 0.5;
    let released = false;
    while (paceDues.length && paceDues[0] <= now + tol) {
      paceDues.shift(); paceRel = now; shown(); released = true;
      if (fromRaf) break;
    }
    if (released && paceTimer) { clearTimeout(paceTimer); paceTimer = 0; }
    if (paceDues.length && !paceTimer) {
      const rafLive = vsyncT && now - vsyncT < 2 * period;
      const delay = Math.max(rafLive ? 4 : 0, paceDues[0] - now + (rafLive ? 4 : 0));
      paceTimer = setTimeout(() => { paceTimer = 0; paceRun(); }, delay);
    }
  };
  if (presentMode === 'paced' && !opts.hz && typeof requestAnimationFrame === 'function') {
    const iv = []; let last = 0;
    const tick = t => {
      if (last && t > last) iv.push(t - last);
      last = t; vsyncT = t;
      paceRun(Math.max(t, performance.now()), true);
      if (iv.length === 32) {
        iv.sort((x, y) => x - y);
        const hz = 1000 / iv[12];
        const snap = [60, 75, 90, 100, 120, 144, 165, 240].find(r => Math.abs(hz - r) / r < 0.08);
        if (hz > 30) {
          const targetHz = hz < 68 ? 60 : (snap || hz);
          period = 1000 / targetHz;
          step = period * paceDiv(targetHz);
        }
        iv.length = 0;
      }
      if (!lost && paceRafOn) requestAnimationFrame(tick);
    };
    requestAnimationFrame(tick);
  }
  const paceGrid = (t, up) => {
    if (opts.pll === false || !vsyncT || performance.now() - vsyncT > 4 * period) return t;
    const k = (t - vsyncT) / period;
    return vsyncT + (up ? Math.ceil(k - 1e-3) : Math.round(k)) * period;
  };
  // Light preset governor (same policy as web/gpu.js paceGovern)
  function paceGovern(g, now, gap, guestMs) {
    if (!(gap > 0 && gap < 250)) { g.a.length = g.n = g.late = g.bad = 0; return 0; }
    if (g.cap === 60) {
      g.n++; if (gap > g.slot * 1.5) g.late++;
      if (now - g.since < 1000) { g.n = g.late = 0; return 0; }   // the clocks are still rising
      if (g.n < 120 && !(g.late > 24)) return 0;
      const share = g.late / g.n; g.n = g.late = 0;
      g.bad = share > 0.05 ? g.bad + 1 : 0;
      if (g.bad < 2 && share <= 0.2) { if (now - g.since > 60000) g.rest = 10000; return 0; }
      g.cap = 30; g.bad = 0; g.next = now + g.rest; g.rest = Math.min(g.rest * 2, 300000); g.a.length = 0;
      return 30;
    }
    g.a.push(guestMs);
    if (g.a.length < 120) return 0;
    const mid = g.a.slice().sort((x, y) => x - y)[60];
    g.a.length = 0;
    if (mid >= g.slot * 1.9 || now < g.next) return 0;
    g.cap = 60; g.since = now; g.n = g.late = g.bad = 0;
    return 60;
  }
  const gov = opts.adaptFps && presentMode === 'paced' ? { cap: 30, slot: 0, n: 0, late: 0, bad: 0, since: 0, next: 0, rest: 10000, a: [] } : null;
  let govDraws = 0;

  function presentFrame(rt, w, th, suppress) {
    syncCanvasSize(w, th);
    if (!suppress) {
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      gl.bindVertexArray(emptyVao);
      gl.useProgram(presProg);
      gl.uniform1i(presGammaLoc, gammaId ? 0 : 1);
      gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, rt.tex); gl.bindSampler(0, (canvas.width === w && canvas.height === th) ? nearestSampler : linearSampler);
      gl.activeTexture(gl.TEXTURE1); gl.bindTexture(gl.TEXTURE_2D, lutTex); gl.bindSampler(1, nearestSampler);
      gl.viewport(0, 0, canvas.width, canvas.height);
      gl.disable(gl.SCISSOR_TEST); gl.disable(gl.DEPTH_TEST); gl.disable(gl.STENCIL_TEST); gl.disable(gl.BLEND); gl.disable(gl.CULL_FACE); gl.disable(gl.POLYGON_OFFSET_FILL);
      gl.colorMask(true, true, true, true); gl.depthMask(false);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      gl.bindVertexArray(mainVao);
      resetGlState();
      lastPresentRt = { id: rt.id, w, h: th };
    }
    gl.flush();
    recordPace();
    if (!suppress && firstFrame) {
      firstFrame = false;
      bootHeld = false;
      onFirst?.();
      pumpCompiles();
      guessScene();
    }
  }

  async function capture() {
    if (!lastPresentRt || lost) return null;
    const rt = res.get(lastPresentRt.id);
    if (!rt || !rt.tex) return null;
    const w = lastPresentRt.w, h = lastPresentRt.h;
    const fboRec = getFbo(rt.id, 0, 0);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, fboRec.fbo);
    const px = new Uint8Array(w * h * 4);
    gl.pixelStorei(gl.PACK_ALIGNMENT, 1);
    gl.readPixels(0, 0, w, h, gl.RGBA, gl.UNSIGNED_BYTE, px);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
    GS.fbo = undefined;
    const rgba = new Uint8ClampedArray(w * h * 4);
    for (let i = 0; i < px.length; i += 4) { rgba[i] = px[i]; rgba[i + 1] = px[i + 1]; rgba[i + 2] = px[i + 2]; rgba[i + 3] = 255; }
    return { w, h, rgba };
  }

  // ---- Packet execution -------------------------------------------------------------------------------------
  function run(slot) {
    pollCompilingPrograms(32);
    pollQueries(false);
    views();
    const h = M.HEAPU32, u8 = M.HEAPU8, f32 = M.HEAPF32, s = box + B_SLOT + slot * B_SLOTN;
    const blob = h[s + 8], end = (h[s] >>> 2) + h[s + 1];
    curUniBase = h[s + 6];
    const tu = performance.now();
    uploadArenas(s);
    pk.upms = performance.now() - tu;
    for (let i = h[s] >>> 2; i < end;) {
      const op = h[i] & 255, a = i + 1;
      i = a + (h[i] >>> 8);
      switch (op) {
        case GPU_DRAW: draw(h, f32, a); break;
        case GPU_CLEAR: clearCmd(h, f32, a); break;
        case GPU_TEXDATA: texData(h, u8, blob, a); break;
        case GPU_TEXTURE: newImage(h[a], { w: h[a + 1], h: h[a + 2], levels: h[a + 3], gf: h[a + 4], target: h[a + 5] & 1 }); break;
        case GPU_CUBE: newImage(h[a], { w: h[a + 1], h: h[a + 1], levels: h[a + 2], gf: h[a + 3], layers: 6, target: h[a + 4] & 1 }); break;
        case GPU_VOLUME: newImage(h[a], { w: h[a + 1], h: h[a + 2], d: h[a + 3], levels: h[a + 4], gf: h[a + 5], dim: '3d' }); break;
        case GPU_TARGET: newImage(h[a], { w: h[a + 1], h: h[a + 2], gf: h[a + 3], target: 1 }); break;
        case GPU_FREE: if (ownStore) ownStore.freeId(h[a]); ownTexBc.delete(h[a]); freeObj(h[a]); break;
        case GPU_PIPE: makePipe(h, a); break;
        case GPU_BINDS: makeBinds(h[a], h, a); break;
        case GPU_UNPIPE: pipeArr[h[a]] = undefined; break;
        case GPU_UNBINDS: bindArr[h[a]] = undefined; break;
        case GPU_BUF: {
          freeObj(h[a]);
          const size = (h[a + 2] + 3) & ~3, target = h[a + 1] ? gl.ELEMENT_ARRAY_BUFFER : gl.ARRAY_BUFFER;
          const obj = gl.createBuffer();
          gl.bindBuffer(target, obj);
          if (target === gl.ELEMENT_ARRAY_BUFFER) GS.ib = obj;
          gl.bufferData(target, Math.max(4, size), gl.STATIC_DRAW);
          bufs.set(h[a], { obj, size, target });
          break;
        }
        case GPU_BUFDATA: bufData(h, u8, blob, a); break;
        case GPU_SHADER: pk.shaders++; shaders.set(h[a], parseShader(h, u8, a)); break;
        case GPU_DECL: decls.set(h[a], parseDecl(h, a)); break;
        case GPU_GAMMA: {
          const r = (blob + h[a]) >>> 1, h16 = new Uint16Array(h.buffer);
          let id = true;
          for (let k = 0; k < 256; k++) for (let c = 0; c < 3; c++) {
            const v = h16[r + 256 * c + k] >>> 8;
            lutData[4 * k + c] = v;
            if (v !== k) id = false;
          }
          gammaId = id;
          gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, lutTex); GS.texUnit[0] = null;
          gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 256, 1, gl.RGBA, gl.UNSIGNED_BYTE, lutData);
          break;
        }
        case GPU_PRESENT: {
          asked.shown++;
          const rt = res.get(h[a]), w = h[a + 1], th = h[a + 2];
          if (!rt || !rt.tex) { shown(); break; }
          globalThis.rnRumFrame?.(pk.draws);
          const nowGate = performance.now();
          if (pk.draws + pk.lateSkip < 100 && !gating) gateArmed = true;
          const needGate = pk.lateSkip > 0 && (firstFrame || gating || (gateArmed && (pk.lateSkip >= 8 || pk.lateSkip * 20 >= Math.max(1, pk.draws))));
          const gateHold = needGate && (!gating || (nowGate - gateStartMs) < GATE_MS);
          if (pk.draws + pk.lateSkip >= 100 && !gateHold) gateArmed = false;
          let releaseGate = false;
          if (gateHold) {
            pk.gate = 1; cumStats.gateHeldFrames++;
            if (!gating) { gating = true; gateStartMs = nowGate; notifySettle({ state: 'loading', pending: inFlightProgs.size + deferQ.length, first: firstFrame }); }
          } else if (gating) {
            gating = false; releaseGate = true; cumStats.gateReleases++;
          }
          presentFrame(rt, w, th, gateHold);
          if (releaseGate) notifySettle({ state: 'ready', pending: 0 });
          if (presentMode === 'immediate') {
            shown();
          } else {
            const now = performance.now();
            if (gov && govDraws + pk.draws >= 100 && !gateHold) {
              const hz = 1000 / period;
              gov.slot = period * Math.max(1, Math.round(hz / 60));
              const cap = paceGovern(gov, now, pacePres ? now - pacePres : 0, paceRel ? now - paceRel : 0);
              if (cap) { paceCap = cap; step = period * paceDiv(hz); report(`gpu_gl.js: light preset paced at ${cap} fps`); }
            }
            pacePres = now;
            const minSlot = paceGrid(Math.max(now + 1, paceDue + step - (step > period ? period * 0.5 : period)), true);
            paceDue = paceDues.length ? paceGrid(Math.min(Math.max(paceDue + step, minSlot), now + 2 * step), false) : minSlot;
            if (paceRel && paceDue < paceRel + 2) paceDue = paceRel + 2;
            paceDues.push(paceDue);
            while (paceDues.length > 2) { paceDues.shift(); paceRel = now; shown(); }
            paceRun(now, false);
          }
          pk.present = 1; frameNo++;
          break;
        }
        case GPU_READ: asked.reads++; readCmd(h, a); break;
        case GPU_BLIT: blitCmd(h, a); break;
        case GPU_QUERY: if (h[a + 1]) asked.queries++; queryCmd(h, a); break;
        case GPU_RESTORE: break;
        case GPU_OWN_STORE: if (ownStore) ownStore.putBuf(h[a], h[a + 1], u8, blob + h[a + 2]); break;
        case GPU_OWN_RESTORE: ownRestore(h, a); break;
        default: fail('unknown command ' + op);
      }
    }
    // Carry any query left open across packets
    for (const q of qOpen) if (q.glqs.length) { q.sum += q.glqs.length * 1024; q.glqs.length = 0; }
    flushQueryBatch();
    pumpCompiles();
  }

  // ---- Mailbox pump loop (matches web/gpu.js) ---------------------------------------------------------------
  let restoreGen = 0;
  const startsRestore = slot => { const h = M.HEAPU32, s = box + B_SLOT + slot * B_SLOTN, i = h[s] >>> 2; return h[s + 1] > 0 && (h[i] & 255) === GPU_RESTORE && h[i + 1] === restoreGen; };
  function drain(done) {
    const h = M.HEAPU32, u8 = M.HEAPU8, s = box + B_SLOT + (done % GPU_SLOTS) * B_SLOTN, blob = h[s + 8], end = (h[s] >>> 2) + h[s + 1];
    for (let i = h[s] >>> 2; i < end;) {
      const op = h[i] & 255, a = i + 1; i = a + (h[i] >>> 8);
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
      } else if (op === GPU_TEXTURE) ownTexBc.set(h[a], !!GF_BC[h[a + 4]]);
      else if (op === GPU_CUBE) ownTexBc.set(h[a], !!GF_BC[h[a + 3]]);
      else if (op === GPU_VOLUME) ownTexBc.set(h[a], !!GF_BC[h[a + 5]]);
      else if (op === GPU_FREE) { ownStore?.freeId(h[a]); ownTexBc.delete(h[a]); }
      else if (op === GPU_OWN_STORE && ownStore) ownStore.putBuf(h[a], h[a + 1], u8, blob + h[a + 2]);
      else if (op === GPU_OWN_RESTORE && ownStore && h[a + 3] >= 2) ownIndex(h, a);
      else if (op === GPU_TEXDATA && ownStore && (h[a + 2] & 0x10000)) {
        const id = h[a], level = h[a + 1], layer = h[a + 2] & 0xffff, w = h[a + 5], th = h[a + 6], d = Math.max(1, h[a + 7]), bpr = h[a + 8], p = blob + h[a + 9];
        const rows = ownTexBc.get(id) ? Math.ceil(th / 4) : th;
        ownStore.putTex(id, level, layer, w, th, bpr, u8, p, Math.min(bpr * rows * d, u8.byteLength - p));
      }
    }
    Atomics.store(M.HEAP32, box + B_DONE, done + 1); ringNotify(M.HEAP32, box, B_DONE);
    postAnswered();
  }

  const shared = typeof SharedArrayBuffer !== 'undefined' && M.HEAP32.buffer instanceof SharedArrayBuffer;
  const inWorker = typeof WorkerGlobalScope !== 'undefined' && self instanceof WorkerGlobalScope;
  const canSyncWait = inWorker && shared && typeof Atomics.wait === 'function' && opts.waitMode !== 'async';
  const ch = new MessageChannel(), yields = [];
  ch.port1.onmessage = () => yields.shift()?.();
  const yieldTask = () => new Promise(f => { yields.push(f); ch.port2.postMessage(0); });

  const diagCols = ['t', 'present', 'ms', 'pipewait', 'upms', 'draws', 'passes', 'pipes', 'shaders', 'skipped', 'parked', 'lateSkip'];
  const DIAG_CAP = 1200, diagPkts = new Array(DIAG_CAP), diagSpikes = [];
  let diagHead = 0, diagCount = 0;
  const diagRecord = (p, tNow) => {
    const row = [Math.round(tNow), p.present, +p.ms.toFixed(2), +p.pipewait.toFixed(2), +p.upms.toFixed(2), p.draws, p.passes, p.pipes, p.shaders, p.skipped, p.parked, p.lateSkip];
    diagPkts[diagHead] = row; diagHead = (diagHead + 1) % DIAG_CAP; if (diagCount < DIAG_CAP) diagCount++;
    if (p.ms >= 25) { if (diagSpikes.length >= 400) diagSpikes.shift(); diagSpikes.push(row); }
  };

  async function pump() {
    let task = performance.now();
    let seq = Atomics.load(M.HEAP32, box + B_DONE);
    for (;;) {
      if (stopped || lost) return;
      views();
      const h = M.HEAP32, done = Atomics.load(h, box + B_DONE);
      if (seq === done) seq = Atomics.load(h, box + B_SEQ);
      if (lost) return;
      if (restoreGen && done !== seq) {
        if (!startsRestore(done % GPU_SLOTS)) { drain(done); continue; }
        restoreGen = 0;
      }
      if (done !== seq) {
        const t0 = performance.now();
        run(done % GPU_SLOTS);
        const wasPresent = pk.present, tEnd = performance.now();
        pk.ms = tEnd - t0;
        diagRecord(pk, tEnd);
        if (opts.onRawPacket) await opts.onRawPacket(M.HEAPU8, M.HEAPU32, box + B_SLOT + (done % GPU_SLOTS) * B_SLOTN, wasPresent, done);
        Atomics.store(M.HEAP32, box + B_DONE, done + 1);
        ringNotify(M.HEAP32, box, B_DONE);
        globalThis.RN_GPU_STATS = { ...pk };
        globalThis.RN_GPU_ONPACKET?.(pk);
        govDraws = wasPresent ? 0 : govDraws + pk.draws;
        for (const k in pk) pk[k] = 0;
        // Yield at present so OffscreenCanvas commits frame and rAF/timers run.
        if (wasPresent || performance.now() - task > (inWorker ? 12 : 8)) { await yieldTask(); task = performance.now(); }
        continue;
      }
      if (qLiveBatches.length || inFlightProgs.size || deferQ.length) {
        pollQueries(false);
        pollCompilingPrograms(8);
        pumpCompiles();
      }
      const asyncBusy = qLiveBatches.length > 0 || paceDues.length > 0 || inFlightProgs.size > 0 || deferQ.length > 0 || (!bootHeld && pcQueue.length > 0);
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
      await onAbort.wait(new Promise(ok => setTimeout(ok, 2))); task = performance.now();
    }
  }

  const stop = () => {
    stopped = true;
    onAbort.cancel();
    if (pcTimer) { clearTimeout(pcTimer); pcTimer = 0; }
    if (rafTimer) { clearInterval(rafTimer); rafTimer = 0; }
    if (paceTimer) { clearTimeout(paceTimer); paceTimer = 0; }
    if (qPollTimer) { clearTimeout(qPollTimer); qPollTimer = 0; }
    paceRafOn = false; paceHeld = null;
    try { views(); Atomics.notify(M.HEAP32, box + B_SEQ); } catch {}
  };

  pumping = true;
  if (opts.restore) restoreGen = (Atomics.add(M.HEAP32, box + B_GEN, 1) + 1) >>> 0;
  const ended = pump().catch(e => {
    const h = M.HEAP32, seq = Atomics.load(h, box + B_SEQ), done = Atomics.load(h, box + B_DONE);
    if (done !== seq) { Atomics.store(h, box + B_DONE, seq); ringNotify(h, box, B_DONE); }
    report('STOP gpu_gl.js: ' + (e?.message || e) + '\n' + (e?.stack || ''));
  });

  const cacheStats = () => ({
    backend: 'webgl2', renderer: rendererName, parallelCompile: !!extPar,
    ...cumStats, progCacheSize: progCache.size, shObjCacheSize: shObjCache.size,
    inFlightProgs: inFlightProgs.size, deferQueueLen: deferQ.length, pcQueueLen: pcQueue.length,
    liveTextures: res.size, liveBuffers: bufs.size, liveShaders: shaders.size, liveDecls: decls.size,
    fbosSize: fbos.size, samplersSize: samplers.size, errors, compileMs: Math.round(compileMs), scene: pcScene,
    own: ownStore ? ownStore.stats() : null,
  });
  const diagDump = () => {
    const packets = new Array(diagCount), start = diagCount < DIAG_CAP ? 0 : diagHead;
    for (let i = 0; i < diagCount; i++) packets[i] = diagPkts[(start + i) % DIAG_CAP];
    return { backend: 'webgl2', adapter: rendererName, presentMode, canvasBacking: { w: canvas.width, h: canvas.height }, cols: diagCols, packets, spikes: diagSpikes.slice(), cacheStats: cacheStats() };
  };

  return {
    backend: 'webgl2', ended, lost: () => lost, errors: () => errors,
    queries: async () => { pollQueries(true); },
    capture,
    prewarming: () => inFlightProgs.size + deferQ.length + pcQueue.length,
    pipesExport: async () => [], seedExport: async () => null, flushPipeCache: async () => {},
    cacheStats, diagDump, feelControl: () => null, feelDump: async () => null,
    setCanvasSize, setCpuPressure: hot => { pcCpuHot = !!hot; if (!pcCpuHot) pumpCompiles(); return true; },
    setScene, stop,
    device: { queue: { onSubmittedWorkDone: async () => { gl.finish(); } } },
  };
}

globalThis.startGpuGL = startGpuGL;
// Inside web/gpu_worker.js (imported via data.gpuUrl = 'gpu_gl.js'), expose startGpu directly.
if (typeof WorkerGlobalScope !== 'undefined' && self instanceof WorkerGlobalScope) {
  globalThis.startGpu = startGpuGL;
}
// Export shader translator for offline verification tests.
globalThis.__rnGlTest = { compactUniforms, collapseShadowPcf4, semAnalyzePs, computeVoMask, wgslToGlsl, rewriteWgslCalls };
})();
