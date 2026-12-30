// Ported from OUTLAST-RE engine/web/bc2etc_gpu.js (5348b37) with two fixes: solid single-index BC blocks (c0!=c1, bits uniform)
// and Fast Path 2 span cap (abs(meanD)<=212), raising Mafia II Ch2 BC2/BC3 RGB PSNR 32.24 -> 35.88 dB (texOver10: 24 -> 2).
'use strict';
// WebGPU compute transcoder: BC1/BC2/BC3 -> ETC2 (etc2-rgb8a1unorm for BC1, etc2-rgba8unorm for BC2/BC3).
// UMD: works via <script> (page), importScripts (classic worker), CommonJS, and ESM default import.
//
// API:
//   globalThis.BC2ETC_GPU = createBcToEtc(device) -> {
//     convert(encoder, { gf, srcBuffer, srcOffset, srcBytesPerRow, blocksX, blocksY, dstBuffer, dstOffset, dstBytesPerRow }),
//     pipelineReady: Promise<void>,
//     destroy(): void,
//   }
//   gf: 1 = BC1 (-> etc2-rgb8a1unorm), 2 = BC2 (-> etc2-rgba8unorm), 3 = BC3 (-> etc2-rgba8unorm).
//
// Fits WebGPU DEFAULT limits (no optional features, no f16, no subgroups, 8 storage buffers,
// 128 MB max storage binding, 256-byte uniform/storage offset alignment).

(function (root, factory) {
  const api = factory();
  if (typeof module === 'object' && module.exports) module.exports = api;
  if (root) root.BC2ETC_GPU = api;
})(typeof globalThis !== 'undefined' ? globalThis : (typeof self !== 'undefined' ? self : this), function () {

  // ---- Build compact packed EAC LUTs once at module load (< 2 ms) ----------------------------------------
  const EAC_MOD = [
    [-3, -6, -9, -15, 2, 5, 8, 14],
    [-3, -7, -10, -13, 2, 6, 9, 12],
    [-2, -5, -8, -13, 1, 4, 7, 12],
    [-2, -4, -6, -13, 1, 3, 5, 12],
    [-3, -6, -8, -12, 2, 5, 7, 11],
    [-3, -7, -9, -11, 2, 6, 8, 10],
    [-4, -7, -8, -11, 3, 6, 7, 10],
    [-3, -5, -8, -11, 2, 4, 7, 10],
    [-2, -6, -8, -10, 1, 5, 7, 9],
    [-2, -5, -8, -10, 1, 4, 7, 9],
    [-2, -4, -8, -10, 1, 3, 7, 9],
    [-2, -5, -7, -10, 1, 4, 6, 9],
    [-3, -4, -7, -10, 2, 3, 6, 9],
    [-1, -2, -3, -10, 0, 1, 2, 9],
    [-4, -6, -8, -9, 3, 5, 7, 8],
    [-3, -5, -7, -9, 2, 4, 6, 8],
  ];

  let _wgslCache = null;

  function buildWgsl() {
    if (_wgslCache) return _wgslCache;

    // 1. Pack EAC_MOD: 16 tables x 8 values -> 32 u32s (4 biased bytes per u32, bias +16 -> [1..30])
    const eacModPacked = new Uint32Array(32);
    for (let t = 0; t < 16; t++) {
      const tab = EAC_MOD[t];
      eacModPacked[t * 2] =
        ((tab[0] + 16) & 255) |
        (((tab[1] + 16) & 255) << 8) |
        (((tab[2] + 16) & 255) << 16) |
        (((tab[3] + 16) & 255) << 24);
      eacModPacked[t * 2 + 1] =
        ((tab[4] + 16) & 255) |
        (((tab[5] + 16) & 255) << 8) |
        (((tab[6] + 16) & 255) << 16) |
        (((tab[7] + 16) & 255) << 24);
    }

    // 2. Precompute BC3 8-value EAC LUT for span 0..255:
    //    EAC8_HDR[span] = tbl | (mul << 4) | ((boff + 128) << 8)
    //    EAC8_MAP[span] = sum_{k=0..7} (map[k] << (k * 3))
    const eac8Hdr = new Uint32Array(256);
    const eac8Map = new Uint32Array(256);
    const vals = new Int32Array(8);
    eac8Hdr[0] = 128 << 8; // boff=0, mul=0, tbl=0
    for (let span = 1; span < 256; span++) {
      vals[0] = span; vals[1] = 0;
      for (let k = 1; k <= 6; k++) vals[k + 1] = ((7 - k) * span / 7) | 0;
      let bestMax = 999, bestSum = 999999, bestT = 0, bestM = 1, bestB = 0;
      for (let t = 0; t < 16; t++) {
        const tab = EAC_MOD[t];
        const mEst = Math.round(span / (tab[7] - tab[3]));
        const mLo = Math.max(1, mEst - 2), mHi = Math.min(15, mEst + 2);
        for (let m = mLo; m <= mHi; m++) {
          const bEst = Math.round((span - (tab[7] + tab[3]) * m) * 0.5);
          for (let b = bEst - 2; b <= bEst + 2; b++) {
            let maxE = 0, sumE = 0;
            for (let k = 0; k < 8; k++) {
              const v = vals[k];
              let bd = 999;
              for (let e = 0; e < 8; e++) {
                const d = Math.abs(b + m * tab[e] - v);
                if (d < bd) bd = d;
              }
              if (bd > maxE) maxE = bd;
              sumE += bd * bd;
            }
            if (maxE < bestMax || (maxE === bestMax && sumE < bestSum)) {
              bestMax = maxE; bestSum = sumE; bestT = t; bestM = m; bestB = b;
            }
          }
        }
      }
      eac8Hdr[span] = (bestT | (bestM << 4) | ((bestB + 128) << 8)) >>> 0;
      const tab = EAC_MOD[bestT];
      let mp = 0;
      for (let k = 0; k < 8; k++) {
        const v = vals[k];
        let bd = 999, be = 0;
        for (let e = 0; e < 8; e++) {
          const d = Math.abs(bestB + bestM * tab[e] - v);
          if (d < bd) { bd = d; be = e; }
        }
        mp |= (be << (k * 3));
      }
      eac8Map[span] = mp >>> 0;
    }
    // Exact full-range span=255 entry (matches bc2etc.js a0=255, a1=0: base=133, mul=12, tbl=2 -> max err 1)
    eac8Hdr[255] = (2 | (12 << 4) | ((133 + 128) << 8)) >>> 0;
    eac8Map[255] = (7 | (3 << 3) | (6 << 6) | (5 << 9) | (4 << 12) | (0 << 15) | (1 << 18) | (2 << 21)) >>> 0;

    // 3. Precompute BC2 4-bit alpha EAC LUT for dn = maxNib - minNib in 0..15:
    //    EAC_BC2_HDR[dn] = tbl | (mul << 4) | ((boff + 128) << 8)
    //    EAC_BC2_MAP[dn*2 + 0] = k=0..7 packed (3 bits each), [dn*2 + 1] = k=8..15 packed (3 bits each)
    const eacBc2Hdr = new Uint32Array(16);
    const eacBc2Map = new Uint32Array(32);
    eacBc2Hdr[0] = 128 << 8;
    for (let dn = 1; dn < 16; dn++) {
      const span = dn * 17;
      let bestMax = 999, bestSum = 999999, bestT = 0, bestM = 1, bestB = 0;
      for (let t = 0; t < 16; t++) {
        const tab = EAC_MOD[t];
        const mEst = Math.round(span / (tab[7] - tab[3]));
        const mLo = Math.max(1, mEst - 2), mHi = Math.min(15, mEst + 2);
        for (let m = mLo; m <= mHi; m++) {
          const bEst = Math.round((span - (tab[7] + tab[3]) * m) * 0.5);
          for (let b = bEst - 3; b <= bEst + 3; b++) {
            let maxE = 0, sumE = 0;
            for (let k = 0; k <= dn; k++) {
              const v = k * 17;
              let bd = 999;
              for (let e = 0; e < 8; e++) {
                const d = Math.abs(b + m * tab[e] - v);
                if (d < bd) bd = d;
              }
              if (bd > maxE) maxE = bd;
              sumE += bd * bd;
            }
            if (maxE < bestMax || (maxE === bestMax && sumE < bestSum)) {
              bestMax = maxE; bestSum = sumE; bestT = t; bestM = m; bestB = b;
            }
          }
        }
      }
      eacBc2Hdr[dn] = (bestT | (bestM << 4) | ((bestB + 128) << 8)) >>> 0;
      const tab = EAC_MOD[bestT];
      let m0 = 0, m1 = 0;
      for (let k = 0; k <= dn; k++) {
        const v = k * 17;
        let bd = 999, be = 0;
        for (let e = 0; e < 8; e++) {
          const d = Math.abs(bestB + bestM * tab[e] - v);
          if (d < bd) { bd = d; be = e; }
        }
        if (k < 8) m0 |= (be << (k * 3));
        else m1 |= (be << ((k - 8) * 3));
      }
      eacBc2Map[dn * 2] = m0 >>> 0;
      eacBc2Map[dn * 2 + 1] = m1 >>> 0;
    }

    const fmtU32 = (arr) => Array.from(arr, (v) => v + 'u').join(',');

    _wgslCache = `
struct Params {
  gf: u32,           // 1=BC1 (-> rgb8a1), 2=BC2 (-> rgba8), 3=BC3 (-> rgba8)
  bx: u32,           // blocksX
  by: u32,           // blocksY
  srcRowWords: u32,  // srcBytesPerRow / 4
  dstRowWords: u32,  // dstBytesPerRow / 4
  srcWordOff: u32,   // (srcOffset - srcBindOff) / 4
  dstWordOff: u32,   // (dstOffset - dstBindOff) / 4
  _pad: u32,
};

@group(0) @binding(0) var<uniform> P: Params;
@group(0) @binding(1) var<storage, read> srcW: array<u32>;
@group(0) @binding(2) var<storage, read_write> dstW: array<u32>;

const ETC_MOD_A = array<i32, 8>(2, 5, 9, 13, 18, 24, 33, 47);
const ETC_MOD_B = array<i32, 8>(8, 17, 29, 42, 60, 80, 106, 183);
const DIST_TBL  = array<i32, 8>(3, 6, 11, 16, 23, 32, 41, 64);

const EAC_MOD_P = array<u32, 32>(${fmtU32(eacModPacked)});
const EAC_BC2_HDR = array<u32, 16>(${fmtU32(eacBc2Hdr)});
const EAC_BC2_MAP = array<u32, 32>(${fmtU32(eacBc2Map)});
const EAC8_HDR = array<u32, 256>(${fmtU32(eac8Hdr)});
const EAC8_MAP = array<u32, 256>(${fmtU32(eac8Map)});

fn bswap32(v: u32) -> u32 {
  return ((v & 0xFFu) << 24u) | ((v & 0xFF00u) << 8u) | ((v >> 8u) & 0xFF00u) | ((v >> 24u) & 0xFFu);
}

fn q5(v: i32) -> u32 {
  let c = clamp(v, 0, 255);
  return u32(((c * 31 + 128) * 257) >> 16);
}
fn q4(v: i32) -> u32 {
  let c = clamp(v, 0, 255);
  return u32(((c + 8) * 3855) >> 16);
}
fn q6(v: i32) -> u32 {
  let c = clamp(v, 0, 255);
  return u32(((c * 63 + 128) * 257) >> 16);
}
fn q7(v: i32) -> u32 {
  let c = clamp(v, 0, 255);
  return u32(((c * 127 + 128) * 257) >> 16);
}
fn e5(v: u32) -> i32 { return i32((v << 3u) | (v >> 2u)); }
fn e4(v: u32) -> i32 { return i32((v << 4u) | v); }

// Branchless nearest table lookup (0..7) for ETC_MOD_B and DIST_TBL
fn pickMod(v: i32) -> u32 {
  return u32(v > 12) + u32(v > 23) + u32(v > 35) + u32(v > 51) + u32(v > 70) + u32(v > 93) + u32(v > 144);
}
fn pickDist(v: i32) -> u32 {
  return u32(v > 4) + u32(v > 8) + u32(v > 13) + u32(v > 19) + u32(v > 27) + u32(v > 36) + u32(v > 52);
}

fn overflowHdr(hi2: u32, lo2: u32) -> u32 {
  return select((7u << 5u) | (hi2 << 3u) | lo2, (hi2 << 3u) | 4u | lo2, (hi2 + lo2) < 4u);
}

fn packPlanar(ro: u32, go: u32, bo: u32, rh: u32, gh: u32, bh: u32, rv: u32, gv: u32, bv: u32) -> vec2<u32> {
  let b63 = (ro >> 1u) & 1u;
  let b55 = (go >> 1u) & 1u;
  let bHdr = overflowHdr((bo >> 3u) & 3u, (bo & 7u) >> 1u);
  let hi = (b63 << 31u) | (ro << 25u) | ((go >> 6u) << 24u) | (b55 << 23u) | ((go & 63u) << 17u)
         | ((bo >> 5u) << 16u) | (bHdr << 8u) | ((bo & 1u) << 7u) | ((rh >> 1u) << 2u) | 2u | (rh & 1u);
  let lo = (gh << 25u) | (bh << 19u) | (rv << 13u) | (gv << 6u) | bv;
  return vec2<u32>(bswap32(hi), bswap32(lo));
}

// Pack 4x2-bit remaps into one u32: m0 | (m1<<2) | (m2<<4) | (m3<<6)
fn remapUniform(bits: u32, M: u32) -> u32 {
  var lsb: u32 = 0u;
  var msb: u32 = 0u;
  for (var y: u32 = 0u; y < 4u; y = y + 1u) {
    let row = (bits >> (y * 8u)) & 0xFFu;
    let v0 = (M >> ((row & 3u) << 1u)) & 3u;
    let v1 = (M >> ((row >> 1u) & 6u)) & 3u;
    let v2 = (M >> ((row >> 3u) & 6u)) & 3u;
    let v3 = (M >> ((row >> 5u) & 6u)) & 3u;
    lsb |= ((v0 & 1u) | ((v1 & 1u) << 4u) | ((v2 & 1u) << 8u) | ((v3 & 1u) << 12u)) << y;
    msb |= (((v0 >> 1u) & 1u) | (((v1 >> 1u) & 1u) << 4u) | (((v2 >> 1u) & 1u) << 8u) | (((v3 >> 1u) & 1u) << 12u)) << y;
  }
  return lsb | (msb << 16u);
}

fn remap2Sub(bits: u32, flip: u32, M0: u32, M1: u32) -> u32 {
  var lsb: u32 = 0u;
  var msb: u32 = 0u;
  if (flip == 0u) {
    for (var y: u32 = 0u; y < 4u; y = y + 1u) {
      let row = (bits >> (y * 8u)) & 0xFFu;
      let v0 = (M0 >> ((row & 3u) << 1u)) & 3u;
      let v1 = (M0 >> ((row >> 1u) & 6u)) & 3u;
      let v2 = (M1 >> ((row >> 3u) & 6u)) & 3u;
      let v3 = (M1 >> ((row >> 5u) & 6u)) & 3u;
      lsb |= ((v0 & 1u) | ((v1 & 1u) << 4u) | ((v2 & 1u) << 8u) | ((v3 & 1u) << 12u)) << y;
      msb |= (((v0 >> 1u) & 1u) | (((v1 >> 1u) & 1u) << 4u) | (((v2 >> 1u) & 1u) << 8u) | (((v3 >> 1u) & 1u) << 12u)) << y;
    }
  } else {
    for (var y: u32 = 0u; y < 4u; y = y + 1u) {
      let row = (bits >> (y * 8u)) & 0xFFu;
      let M = select(M0, M1, y >= 2u);
      let v0 = (M >> ((row & 3u) << 1u)) & 3u;
      let v1 = (M >> ((row >> 1u) & 6u)) & 3u;
      let v2 = (M >> ((row >> 3u) & 6u)) & 3u;
      let v3 = (M >> ((row >> 5u) & 6u)) & 3u;
      lsb |= ((v0 & 1u) | ((v1 & 1u) << 4u) | ((v2 & 1u) << 8u) | ((v3 & 1u) << 12u)) << y;
      msb |= (((v0 >> 1u) & 1u) | (((v1 >> 1u) & 1u) << 4u) | (((v2 >> 1u) & 1u) << 8u) | (((v3 >> 1u) & 1u) << 12u)) << y;
    }
  }
  return lsb | (msb << 16u);
}

struct SubFit {
  err: i32,
  tbl: u32,
  map: u32,
};

fn fitSubblock(
  br: i32, bg: i32, bb: i32,
  pr: vec4<i32>, pg: vec4<i32>, pb: vec4<i32>,
  cnt: vec4<i32>
) -> SubFit {
  var maxAbs: i32 = 0;
  var d = vec4<i32>(0);
  if (cnt.x > 0) { d.x = (((pr.x - br) + (pg.x - bg) + (pb.x - bb)) * 21846) >> 16u; maxAbs = max(maxAbs, abs(d.x)); }
  if (cnt.y > 0) { d.y = (((pr.y - br) + (pg.y - bg) + (pb.y - bb)) * 21846) >> 16u; maxAbs = max(maxAbs, abs(d.y)); }
  if (cnt.z > 0) { d.z = (((pr.z - br) + (pg.z - bg) + (pb.z - bb)) * 21846) >> 16u; maxAbs = max(maxAbs, abs(d.z)); }
  if (cnt.w > 0) { d.w = (((pr.w - br) + (pg.w - bg) + (pb.w - bb)) * 21846) >> 16u; maxAbs = max(maxAbs, abs(d.w)); }

  let tEst = pickMod(maxAbs);
  let tLo = select(0u, tEst - 1u, tEst > 0u);
  var bestErr: i32 = 0x7FFFFFFF;
  var bestT: u32 = tEst;
  var bestM: u32 = 0u;

  for (var t: u32 = tLo; t <= tEst; t = t + 1u) {
    let a = ETC_MOD_A[t];
    let b = ETC_MOD_B[t];
    let mid = (a + b) >> 1u;
    var err: i32 = 0;
    var m: u32 = 0u;

    for (var k: u32 = 0u; k < 4u; k = k + 1u) {
      let ck = cnt[k];
      if (ck > 0) {
        let dk = d[k];
        var mv: i32;
        var mc: u32;
        if (dk >= 0) {
          if (dk > mid) { mc = 1u; mv = b; } else { mc = 0u; mv = a; }
        } else {
          if (-dk > mid) { mc = 3u; mv = -b; } else { mc = 2u; mv = -a; }
        }
        m |= mc << (k * 2u);
        let er = clamp(br + mv, 0, 255) - pr[k];
        let eg = clamp(bg + mv, 0, 255) - pg[k];
        let eb = clamp(bb + mv, 0, 255) - pb[k];
        err += ck * (er * er + eg * eg + eb * eb);
      }
    }
    if (err < bestErr) { bestErr = err; bestT = t; bestM = m; }
  }
  return SubFit(bestErr, bestT, bestM);
}

// ---- BC1/BC2/BC3 color block -> 8-byte ETC2 (etc2-rgb8a1unorm if isA1, else etc2-rgb8unorm) ------------
fn encodeColor(w0: u32, bits: u32, isA1: bool) -> vec2<u32> {
  let c0 = w0 & 0xFFFFu;
  let c1 = w0 >> 16u;
  let r0_5 = (c0 >> 11u) & 31u;
  let g0_6 = (c0 >> 5u) & 63u;
  let b0_5 = c0 & 31u;
  let r1_5 = (c1 >> 11u) & 31u;
  let g1_6 = (c1 >> 5u) & 63u;
  let b1_5 = c1 & 31u;

  let is3 = isA1 && (c0 <= c1);
  let hasPunch = is3 && ((bits & (bits >> 1u) & 0x55555555u) != 0u);

  // Fast path 0: Solid opaque block -> Planar 6-7-6 (exact for single-index DXT blocks too, e.g. c0=0xffff, c1=0, bits=0)
  if (!hasPunch && (c0 == c1 || bits == 0u || bits == 0x55555555u || bits == 0xAAAAAAAAu || bits == 0xFFFFFFFFu)) {
    var sr: u32; var sg: u32; var sb: u32;
    if (c0 == c1 || bits == 0u) {
      sr = (r0_5 << 1u) | (r0_5 >> 4u); sg = (g0_6 << 1u) | (g0_6 >> 5u); sb = (b0_5 << 1u) | (b0_5 >> 4u);
    } else if (bits == 0x55555555u) {
      sr = (r1_5 << 1u) | (r1_5 >> 4u); sg = (g1_6 << 1u) | (g1_6 >> 5u); sb = (b1_5 << 1u) | (b1_5 >> 4u);
    } else {
      let er0 = i32((r0_5 * 255u) / 31u); let eg0 = i32((g0_6 * 255u) / 63u); let eb0 = i32((b0_5 * 255u) / 31u);
      let er1 = i32((r1_5 * 255u) / 31u); let eg1 = i32((g1_6 * 255u) / 63u); let eb1 = i32((b1_5 * 255u) / 31u);
      if (bits == 0xAAAAAAAAu) {
        if (!is3) { sr = q6((2 * er0 + er1) / 3); sg = q7((2 * eg0 + eg1) / 3); sb = q6((2 * eb0 + eb1) / 3); }
        else { sr = q6((er0 + er1) >> 1u); sg = q7((eg0 + eg1) >> 1u); sb = q6((eb0 + eb1) >> 1u); }
      } else {
        if (!is3) { sr = q6((er0 + 2 * er1) / 3); sg = q7((eg0 + 2 * eg1) / 3); sb = q6((eb0 + 2 * eb1) / 3); }
        else { sr = 0u; sg = 0u; sb = 0u; }
      }
    }
    return packPlanar(sr, sg, sb, sr, sg, sb, sr, sg, sb);
  }

  let r0 = i32((r0_5 * 255u) / 31u);
  let g0 = i32((g0_6 * 255u) / 63u);
  let bl0 = i32((b0_5 * 255u) / 31u);
  let r1 = i32((r1_5 * 255u) / 31u);
  let g1 = i32((g1_6 * 255u) / 63u);
  let bl1 = i32((b1_5 * 255u) / 31u);

  let dr = r0 - r1;
  let dg = g0 - g1;
  let db = bl0 - bl1;
  let meanD = ((dr + dg + db) * 21846) >> 16u;
  let dev = abs(dr - meanD) + abs(dg - meanD) + abs(db - meanD);

  // Fast path 1: BC1 punch-through transparent -> ETC2 RGB8A1 with opaque=0
  if (hasPunch) {
    let mr = (r0 + r1) >> 1u;
    let mg = (g0 + g1) >> 1u;
    let mb = (bl0 + bl1) >> 1u;
    let r5 = q5(mr);
    let g5 = q5(mg);
    let b5 = q5(mb);
    let t = pickMod(abs(meanD) >> 1u);
    // opaque=0 (bit 33 clear), dR=dG=dB=0: idx 0=base, 1=base+b, 2=transparent(0,0,0,0), 3=base-b
    let dHi = (r5 << 27u) | (g5 << 19u) | (b5 << 11u) | (t << 5u) | (t << 2u);
    // BC1 code 0->c0(+/-b), 1->c1(-/+b), 2->mid(0), 3->trans(2)
    let dMap = select(3u | (1u << 2u) | (0u << 4u) | (2u << 6u), 1u | (3u << 2u) | (0u << 4u) | (2u << 6u), meanD >= 0);

    if (dev <= 24) {
      return vec2<u32>(bswap32(dHi), bswap32(remapUniform(bits, dMap)));
    }

    // Also test T-mode with opaque=0 for high-chroma punch-through blocks:
    // idx 0 = c1_rgb (4-bit), idx 1 = c2_rgb + d, idx 2 = transparent(0,0,0,0), idx 3 = c2_rgb - d
    var tc = vec4<i32>(0);
    for (var i: u32 = 0u; i < 16u; i = i + 1u) {
      let c = (bits >> (i * 2u)) & 3u;
      if (c == 0u) { tc.x += 1; } else if (c == 1u) { tc.y += 1; } else if (c == 2u) { tc.z += 1; }
    }
    let br = e5(r5); let bg = e5(g5); let bb = e5(b5);
    let bVal = select(-ETC_MOD_B[t], ETC_MOD_B[t], meanD >= 0);
    let dr0 = clamp(br + bVal, 0, 255) - r0; let dg0 = clamp(bg + bVal, 0, 255) - g0; let db0 = clamp(bb + bVal, 0, 255) - bl0;
    let dr1 = clamp(br - bVal, 0, 255) - r1; let dg1 = clamp(bg - bVal, 0, 255) - g1; let db1 = clamp(bb - bVal, 0, 255) - bl1;
    let dr2 = br - mr; let dg2 = bg - mg; let db2 = bb - mb;
    let diffErr = tc.x * (dr0 * dr0 + dg0 * dg0 + db0 * db0)
                + tc.y * (dr1 * dr1 + dg1 * dg1 + db1 * db1)
                + tc.z * (dr2 * dr2 + dg2 * dg2 + db2 * db2);

    // T-mode candidate: put c0 in c1_rgb (idx 0), and (c1 + mid)/2 in c2_rgb (idx 1/3 for mid/c1)
    let tr1 = q4(r0); let tg1 = q4(g0); let tb1 = q4(bl0);
    let tr2 = q4((r1 + mr) >> 1u); let tg2 = q4((g1 + mg) >> 1u); let tb2 = q4((bl1 + mb) >> 1u);
    let dmT = (((mr - r1) + (mg - g1) + (mb - bl1)) * 10923) >> 16u; // /6 -> half of (mid - c1)
    let dIdx = pickDist(abs(dmT));
    let dT = select(-DIST_TBL[dIdx], DIST_TBL[dIdx], dmT >= 0);
    let er0 = e4(tr1) - r0; let eg0 = e4(tg1) - g0; let eb0 = e4(tb1) - bl0;
    let er2 = clamp(e4(tr2) + dT, 0, 255) - mr; let eg2 = clamp(e4(tg2) + dT, 0, 255) - mg; let eb2 = clamp(e4(tb2) + dT, 0, 255) - mb;
    let er1 = clamp(e4(tr2) - dT, 0, 255) - r1; let eg1 = clamp(e4(tg2) - dT, 0, 255) - g1; let eb1 = clamp(e4(tb2) - dT, 0, 255) - bl1;
    let tErr = tc.x * (er0 * er0 + eg0 * eg0 + eb0 * eb0)
             + tc.y * (er1 * er1 + eg1 * eg1 + eb1 * eb1)
             + tc.z * (er2 * er2 + eg2 * eg2 + eb2 * eb2);

    if (tErr < diffErr) {
      let tHdr = overflowHdr(tr1 >> 2u, tr1 & 3u);
      // T-mode with opaque=0 (bit 33 = 0): R+dR overflow triggers T-mode even when opaque=0
      let tHi = (tHdr << 24u) | (tg1 << 20u) | (tb1 << 16u) | (tr2 << 12u) | (tg2 << 8u) | (tb2 << 4u)
              | ((dIdx & 6u) << 1u) | (dIdx & 1u);
      // code 0->0(c1), code 1->3/1(c2-d), code 2->1/3(c2+d), code 3->2(trans)
      let tMap = select(0u | (1u << 2u) | (3u << 4u) | (2u << 6u), 0u | (3u << 2u) | (1u << 4u) | (2u << 6u), dmT >= 0);
      return vec2<u32>(bswap32(tHi), bswap32(remapUniform(bits, tMap)));
    }
    return vec2<u32>(bswap32(dHi), bswap32(remapUniform(bits, dMap)));
  }

  // Fast path 2: Luminance-aligned 4-color block -> single-color Differential (opaque=1; cap at table 6 span so 255 doesn't clip to 229)
  if (!is3 && dev <= 20 && abs(meanD) <= 212) {
    let r5 = q5((r0 + r1) >> 1u);
    let g5 = q5((g0 + g1) >> 1u);
    let b5 = q5((bl0 + bl1) >> 1u);
    let t = pickMod(abs(meanD) >> 1u);
    let hi = (r5 << 27u) | (g5 << 19u) | (b5 << 11u) | (t << 5u) | (t << 2u) | 2u;
    let m = select(3u | (1u << 2u) | (2u << 4u) | (0u << 6u), 1u | (3u << 2u) | (0u << 4u) | (2u << 6u), meanD >= 0);
    return vec2<u32>(bswap32(hi), bswap32(remapUniform(bits, m)));
  }

  // Build 4-color BC palette
  var pr: vec4<i32>;
  var pg: vec4<i32>;
  var pb: vec4<i32>;
  if (!is3) {
    pr = vec4<i32>(r0, r1, ((2 * r0 + r1) * 21846) >> 16u, ((r0 + 2 * r1) * 21846) >> 16u);
    pg = vec4<i32>(g0, g1, ((2 * g0 + g1) * 21846) >> 16u, ((g0 + 2 * g1) * 21846) >> 16u);
    pb = vec4<i32>(bl0, bl1, ((2 * bl0 + bl1) * 21846) >> 16u, ((bl0 + 2 * bl1) * 21846) >> 16u);
  } else {
    pr = vec4<i32>(r0, r1, (r0 + r1) >> 1u, 0);
    pg = vec4<i32>(g0, g1, (g0 + g1) >> 1u, 0);
    pb = vec4<i32>(bl0, bl1, (bl0 + bl1) >> 1u, 0);
  }

  // Compute subblock & planar statistics in one 4x4 pass
  var sL: i32 = 0; var sR: i32 = 0; var sT: i32 = 0; var sB: i32 = 0;
  var sumXW: i32 = 0; var sumYW: i32 = 0;
  var cntL = vec4<i32>(0); var cntR = vec4<i32>(0);
  var cntT = vec4<i32>(0); var cntB = vec4<i32>(0);

  for (var y: u32 = 0u; y < 4u; y = y + 1u) {
    let row = (bits >> (y * 8u)) & 0xFFu;
    let yw = i32(y) * 2 - 3;
    var rs: i32 = 0;
    for (var x: u32 = 0u; x < 4u; x = x + 1u) {
      let c = (row >> (x * 2u)) & 3u;
      // BC4 weight: 0->0, 1->3, 2->1, 3->2
      let w = select(select(select(0, 3, c == 1u), 1, c == 2u), 2, c == 3u);
      rs += w;
      sumXW += (i32(x) * 2 - 3) * w;
      if (x < 2u) {
        sL += w;
        if (c == 0u) { cntL.x += 1; } else if (c == 1u) { cntL.y += 1; } else if (c == 2u) { cntL.z += 1; } else { cntL.w += 1; }
      } else {
        sR += w;
        if (c == 0u) { cntR.x += 1; } else if (c == 1u) { cntR.y += 1; } else if (c == 2u) { cntR.z += 1; } else { cntR.w += 1; }
      }
      if (y < 2u) {
        if (c == 0u) { cntT.x += 1; } else if (c == 1u) { cntT.y += 1; } else if (c == 2u) { cntT.z += 1; } else { cntT.w += 1; }
      } else {
        if (c == 0u) { cntB.x += 1; } else if (c == 1u) { cntB.y += 1; } else if (c == 2u) { cntB.z += 1; } else { cntB.w += 1; }
      }
    }
    sumYW += yw * rs;
    if (y < 2u) { sT += rs; } else { sB += rs; }
  }

  let flip = select(0u, 1u, abs(sT - sB) > abs(sL - sR));
  let cnt0 = select(cntL, cntT, flip == 1u);
  let cnt1 = select(cntR, cntB, flip == 1u);
  let tc = cnt0 + cnt1;

  // Candidate 1: Planar mode (6-7-6 bit independent RGB planes, opaque=1)
  var planarErr: i32 = 0x7FFFFFFF;
  var planarOk: bool = false;
  var wO80: i32 = 0; var wH80: i32 = 0; var wV80: i32 = 0;
  if (!is3) {
    let sumW = sT + sB;
    wO80 = 5 * sumW - 3 * sumXW - 3 * sumYW;
    wH80 = wO80 + 8 * sumXW;
    wV80 = wO80 + 8 * sumYW;
    if (wO80 >= 0 && wO80 <= 240 && wH80 >= 0 && wH80 <= 240 && wV80 >= 0 && wV80 <= 240) {
      let sumW2 = 9 * tc.y + tc.z + 4 * tc.w;
      let sseW80 = max(0, 80 * sumW2 - 5 * sumW * sumW - sumXW * sumXW - sumYW * sumYW);
      let d2 = dr * dr + dg * dg + db * db;
      // Avoid i32 overflow when sseW80 * d2 is large: compute in u32 or float-free split
      let q = (f32(sseW80) * f32(d2)) / 720.0;
      planarErr = i32(min(q, 1e9)) + 120;
      planarOk = true;
      if (planarErr < 450) {
        return packPlanar(
          q6(r0 - (wO80 * dr) / 240), q7(g0 - (wO80 * dg) / 240), q6(bl0 - (wO80 * db) / 240),
          q6(r0 - (wH80 * dr) / 240), q7(g0 - (wH80 * dg) / 240), q6(bl0 - (wH80 * db) / 240),
          q6(r0 - (wV80 * dr) / 240), q7(g0 - (wV80 * dg) / 240), q6(bl0 - (wV80 * db) / 240)
        );
      }
    }
  }

  // Candidate 2: 2-subblock Differential (5-bit) or Individual (4-bit, only when !isA1)
  let mr0 = (cnt0.x * pr.x + cnt0.y * pr.y + cnt0.z * pr.z + cnt0.w * pr.w + 4) >> 3u;
  let mg0 = (cnt0.x * pg.x + cnt0.y * pg.y + cnt0.z * pg.z + cnt0.w * pg.w + 4) >> 3u;
  let mb0 = (cnt0.x * pb.x + cnt0.y * pb.y + cnt0.z * pb.z + cnt0.w * pb.w + 4) >> 3u;
  let mr1 = (cnt1.x * pr.x + cnt1.y * pr.y + cnt1.z * pr.z + cnt1.w * pr.w + 4) >> 3u;
  let mg1 = (cnt1.x * pg.x + cnt1.y * pg.y + cnt1.z * pg.z + cnt1.w * pg.w + 4) >> 3u;
  let mb1 = (cnt1.x * pb.x + cnt1.y * pb.y + cnt1.z * pb.z + cnt1.w * pb.w + 4) >> 3u;

  var ar0 = q5(mr0); var ag0 = q5(mg0); var ab0 = q5(mb0);
  var ar1 = q5(mr1); var ag1 = q5(mg1); var ab1 = q5(mb1);
  var dR5 = i32(ar1) - i32(ar0);
  var dG5 = i32(ag1) - i32(ag0);
  var dB5 = i32(ab1) - i32(ab0);
  let canDiff = (dR5 >= -4 && dR5 <= 3 && dG5 >= -4 && dG5 <= 3 && dB5 >= -4 && dB5 <= 3);

  var subErr: i32;
  var candHi: u32;
  var subM0: u32;
  var subM1: u32;

  if (canDiff || isA1) {
    // In etc2-rgb8a1unorm, Individual mode does not exist; clamp delta to [-4, 3] centered on midpoint
    if (!canDiff) {
      if (dR5 < -4) { let mid = (i32(ar0) + i32(ar1)) >> 1u; ar0 = u32(clamp(mid + 2, 4, 31)); ar1 = ar0 - 4u; dR5 = -4; }
      else if (dR5 > 3) { let mid = (i32(ar0) + i32(ar1)) >> 1u; ar0 = u32(clamp(mid - 1, 0, 28)); ar1 = ar0 + 3u; dR5 = 3; }
      if (dG5 < -4) { let mid = (i32(ag0) + i32(ag1)) >> 1u; ag0 = u32(clamp(mid + 2, 4, 31)); ag1 = ag0 - 4u; dG5 = -4; }
      else if (dG5 > 3) { let mid = (i32(ag0) + i32(ag1)) >> 1u; ag0 = u32(clamp(mid - 1, 0, 28)); ag1 = ag0 + 3u; dG5 = 3; }
      if (dB5 < -4) { let mid = (i32(ab0) + i32(ab1)) >> 1u; ab0 = u32(clamp(mid + 2, 4, 31)); ab1 = ab0 - 4u; dB5 = -4; }
      else if (dB5 > 3) { let mid = (i32(ab0) + i32(ab1)) >> 1u; ab0 = u32(clamp(mid - 1, 0, 28)); ab1 = ab0 + 3u; dB5 = 3; }
    }
    let f0 = fitSubblock(e5(ar0), e5(ag0), e5(ab0), pr, pg, pb, cnt0);
    let f1 = fitSubblock(e5(ar1), e5(ag1), e5(ab1), pr, pg, pb, cnt1);
    subErr = f0.err + f1.err;
    subM0 = f0.map;
    subM1 = f1.map;
    candHi = (ar0 << 27u) | ((u32(dR5) & 7u) << 24u)
           | (ag0 << 19u) | ((u32(dG5) & 7u) << 16u)
           | (ab0 << 11u) | ((u32(dB5) & 7u) << 8u)
           | (f0.tbl << 5u) | (f1.tbl << 2u) | 2u | flip;
  } else {
    let ir0 = q4(mr0); let ig0 = q4(mg0); let ib0 = q4(mb0);
    let ir1 = q4(mr1); let ig1 = q4(mg1); let ib1 = q4(mb1);
    let f0 = fitSubblock(e4(ir0), e4(ig0), e4(ib0), pr, pg, pb, cnt0);
    let f1 = fitSubblock(e4(ir1), e4(ig1), e4(ib1), pr, pg, pb, cnt1);
    subErr = f0.err + f1.err;
    subM0 = f0.map;
    subM1 = f1.map;
    candHi = (ir0 << 28u) | (ir1 << 24u)
           | (ig0 << 20u) | (ig1 << 16u)
           | (ib0 << 12u) | (ib1 << 8u)
           | (f0.tbl << 5u) | (f1.tbl << 2u) | flip;
  }

  // Candidate 3: H-mode (opaque=1) for high-chroma / large-delta blocks
  var bestErr = subErr;
  var useH = false;
  var hHi: u32 = 0u;
  var hMap: u32 = 0u;

  if (!is3 && (bestErr > 1000 || (isA1 && !canDiff))) {
    let hr1 = q4(((5 * r0 + r1 + 3) * 10923) >> 16u);
    let hg1 = q4(((5 * g0 + g1 + 3) * 10923) >> 16u);
    let hb1 = q4(((5 * bl0 + bl1 + 3) * 10923) >> 16u);
    let hr2 = q4(((r0 + 5 * r1 + 3) * 10923) >> 16u);
    let hg2 = q4(((g0 + 5 * g1 + 3) * 10923) >> 16u);
    let hb2 = q4(((bl0 + 5 * bl1 + 3) * 10923) >> 16u);
    let c1v = (hr1 << 8u) | (hg1 << 4u) | hb1;
    let c2v = (hr2 << 8u) | (hg2 << 4u) | hb2;
    var dIdx = pickDist((abs(meanD) * 10923) >> 16u);
    var swap = false;
    if (c1v == c2v) {
      dIdx |= 1u;
    } else if ((dIdx & 1u) != select(0u, 1u, c1v >= c2v)) {
      swap = true;
    }
    let d = DIST_TBL[dIdx];
    let sgn = select(-d, d, meanD >= 0);
    let rA = e4(hr1); let gA = e4(hg1); let bA = e4(hb1);
    let rB = e4(hr2); let gB = e4(hg2); let bB = e4(hb2);
    var hErr: i32 = 0;
    if (tc.x > 0) {
      let er = clamp(rA + sgn, 0, 255) - pr.x; let eg = clamp(gA + sgn, 0, 255) - pg.x; let eb = clamp(bA + sgn, 0, 255) - pb.x;
      hErr += tc.x * (er * er + eg * eg + eb * eb);
    }
    if (tc.z > 0) {
      let er = clamp(rA - sgn, 0, 255) - pr.z; let eg = clamp(gA - sgn, 0, 255) - pg.z; let eb = clamp(bA - sgn, 0, 255) - pb.z;
      hErr += tc.z * (er * er + eg * eg + eb * eb);
    }
    if (tc.w > 0) {
      let er = clamp(rB + sgn, 0, 255) - pr.w; let eg = clamp(gB + sgn, 0, 255) - pg.w; let eb = clamp(bB + sgn, 0, 255) - pb.w;
      hErr += tc.w * (er * er + eg * eg + eb * eb);
    }
    if (tc.y > 0) {
      let er = clamp(rB - sgn, 0, 255) - pr.y; let eg = clamp(gB - sgn, 0, 255) - pg.y; let eb = clamp(bB - sgn, 0, 255) - pb.y;
      hErr += tc.y * (er * er + eg * eg + eb * eb);
    }
    if (hErr < bestErr) {
      bestErr = hErr;
      useH = true;
      let er1 = select(hr1, hr2, swap); let eg1 = select(hg1, hg2, swap); let eb1 = select(hb1, hb2, swap);
      let er2 = select(hr2, hr1, swap); let eg2 = select(hg2, hg1, swap); let eb2 = select(hb2, hb1, swap);
      let g1a = eg1 >> 1u; let g1b = eg1 & 1u;
      let b1a = eb1 >> 3u; let b1b = eb1 & 7u;
      let bit63 = (g1a >> 2u) & 1u;
      let gHdr = overflowHdr((g1b << 1u) | b1a, b1b >> 1u);
      hHi = (bit63 << 31u) | (er1 << 27u) | (g1a << 24u) | (gHdr << 16u) | ((b1b & 1u) << 15u)
          | (er2 << 11u) | (eg2 << 7u) | (eb2 << 3u) | ((dIdx & 4u) | 2u | ((dIdx >> 1u) & 1u));
      if (!swap) {
        hMap = select(1u | (2u << 2u) | (0u << 4u) | (3u << 6u), 0u | (3u << 2u) | (1u << 4u) | (2u << 6u), meanD >= 0);
      } else {
        hMap = select(3u | (0u << 2u) | (2u << 4u) | (1u << 6u), 2u | (1u << 2u) | (3u << 4u) | (0u << 6u), meanD >= 0);
      }
    }
  }

  if (planarOk && planarErr < bestErr) {
    return packPlanar(
      q6(r0 - (wO80 * dr) / 240), q7(g0 - (wO80 * dg) / 240), q6(bl0 - (wO80 * db) / 240),
      q6(r0 - (wH80 * dr) / 240), q7(g0 - (wH80 * dg) / 240), q6(bl0 - (wH80 * db) / 240),
      q6(r0 - (wV80 * dr) / 240), q7(g0 - (wV80 * dg) / 240), q6(bl0 - (wV80 * db) / 240)
    );
  }
  if (useH) {
    return vec2<u32>(bswap32(hHi), bswap32(remapUniform(bits, hMap)));
  }
  return vec2<u32>(bswap32(candHi), bswap32(remap2Sub(bits, flip, subM0, subM1)));
}

// ---- Alpha block transcoders: BC2 / BC3 -> 8-byte EAC --------------------------------------------------
fn packEac(base: u32, mul: u32, tbl: u32, hi24: u32, lo24: u32) -> vec2<u32> {
  let w0 = (base << 24u) | (mul << 20u) | (tbl << 16u) | (hi24 >> 8u);
  let w1 = ((hi24 & 0xFFu) << 24u) | lo24;
  return vec2<u32>(bswap32(w0), bswap32(w1));
}

fn encodeEacBc2(aLo: u32, aHi: u32) -> vec2<u32> {
  if (aLo == aHi && (((aLo ^ (aLo >> 4u)) & 0x0FFFFFFFu) == 0u)) {
    return packEac((aLo & 15u) * 17u, 0u, 0u, 0u, 0u);
  }
  var mn: u32 = 15u;
  var mx: u32 = 0u;
  for (var i: u32 = 0u; i < 8u; i = i + 1u) {
    let n0 = (aLo >> (i * 4u)) & 15u;
    let n1 = (aHi >> (i * 4u)) & 15u;
    mn = min(mn, min(n0, n1));
    mx = max(mx, max(n0, n1));
  }
  let dn = mx - mn;
  let hdr = EAC_BC2_HDR[dn];
  let tbl = hdr & 15u;
  let mul = (hdr >> 4u) & 15u;
  let boff = i32(hdr >> 8u) - 128;
  let base = u32(clamp(i32(mn) * 17 + boff, 0, 255));
  let m0 = EAC_BC2_MAP[dn * 2u];
  let m1 = EAC_BC2_MAP[dn * 2u + 1u];

  var hi24: u32 = 0u;
  var lo24: u32 = 0u;
  for (var x: u32 = 0u; x < 2u; x = x + 1u) {
    for (var y: u32 = 0u; y < 4u; y = y + 1u) {
      let idx = y * 4u + x;
      let nib = select((aHi >> ((idx - 8u) * 4u)) & 15u, (aLo >> (idx * 4u)) & 15u, idx < 8u);
      let k = nib - mn;
      let e = select((m1 >> ((k - 8u) * 3u)) & 7u, (m0 >> (k * 3u)) & 7u, k < 8u);
      hi24 = (hi24 << 3u) | e;
    }
  }
  for (var x: u32 = 2u; x < 4u; x = x + 1u) {
    for (var y: u32 = 0u; y < 4u; y = y + 1u) {
      let idx = y * 4u + x;
      let nib = select((aHi >> ((idx - 8u) * 4u)) & 15u, (aLo >> (idx * 4u)) & 15u, idx < 8u);
      let k = nib - mn;
      let e = select((m1 >> ((k - 8u) * 3u)) & 7u, (m0 >> (k * 3u)) & 7u, k < 8u);
      lo24 = (lo24 << 3u) | e;
    }
  }
  return packEac(base, mul, tbl, hi24, lo24);
}

fn eacModVal(tbl: u32, e: u32) -> i32 {
  let word = EAC_MOD_P[tbl * 2u + (e >> 2u)];
  return i32((word >> ((e & 3u) * 8u)) & 255u) - 16;
}

fn encodeEacBc3(w0: u32, w1: u32) -> vec2<u32> {
  let a0 = w0 & 255u;
  let a1 = (w0 >> 8u) & 255u;
  // Unpack 48-bit index field into two 24-bit halves (pixels 0..7 in aLo, 8..15 in aHi)
  let aLo = (w0 >> 16u) | ((w1 & 0xFFu) << 16u);
  let aHi = w1 >> 8u;

  if (a0 > a1) {
    let span = a0 - a1;
    let hdr = EAC8_HDR[span];
    let tbl = hdr & 15u;
    let mul = (hdr >> 4u) & 15u;
    let boff = i32(hdr >> 8u) - 128;
    let base = u32(clamp(i32(a1) + boff, 0, 255));
    let mp = EAC8_MAP[span];

    var hi24: u32 = 0u;
    var lo24: u32 = 0u;
    for (var x: u32 = 0u; x < 2u; x = x + 1u) {
      for (var y: u32 = 0u; y < 4u; y = y + 1u) {
        let idx = y * 4u + x;
        let ai = select((aHi >> ((idx - 8u) * 3u)) & 7u, (aLo >> (idx * 3u)) & 7u, idx < 8u);
        hi24 = (hi24 << 3u) | ((mp >> (ai * 3u)) & 7u);
      }
    }
    for (var x: u32 = 2u; x < 4u; x = x + 1u) {
      for (var y: u32 = 0u; y < 4u; y = y + 1u) {
        let idx = y * 4u + x;
        let ai = select((aHi >> ((idx - 8u) * 3u)) & 7u, (aLo >> (idx * 3u)) & 7u, idx < 8u);
        lo24 = (lo24 << 3u) | ((mp >> (ai * 3u)) & 7u);
      }
    }
    return packEac(base, mul, tbl, hi24, lo24);
  }

  // BC3 6-value + 0/255 mode (a0 <= a1)
  if (a0 == a1 && aLo == 0u && aHi == 0u) {
    return packEac(a0, 0u, 0u, 0u, 0u);
  }
  let ia0 = i32(a0);
  let ia1 = i32(a1);
  var vals = array<i32, 8>(
    ia0,
    ia1,
    ((4 * ia0 + ia1) * 13108) >> 16u,
    ((3 * ia0 + 2 * ia1) * 13108) >> 16u,
    ((2 * ia0 + 3 * ia1) * 13108) >> 16u,
    ((ia0 + 4 * ia1) * 13108) >> 16u,
    0,
    255
  );
  var usedMask: u32 = 0u;
  for (var i: u32 = 0u; i < 8u; i = i + 1u) {
    usedMask |= (1u << ((aLo >> (i * 3u)) & 7u)) | (1u << ((aHi >> (i * 3u)) & 7u));
  }
  var mn: i32 = 255;
  var mx: i32 = 0;
  for (var k: u32 = 0u; k < 8u; k = k + 1u) {
    if ((usedMask & (1u << k)) != 0u) {
      mn = min(mn, vals[k]);
      mx = max(mx, vals[k]);
    }
  }
  if (mn == mx) {
    return packEac(u32(mn), 0u, 0u, 0u, 0u);
  }
  let span = u32(mx - mn);
  var tbl: u32;
  var mul: u32;
  var base: i32;
  if (mn == 0 && mx == 255) {
    if ((usedMask & 0x3Fu) == 0u) { base = 128; mul = 15u; tbl = 0u; }
    else { base = 133; mul = 12u; tbl = 2u; }
  } else {
    let hdr = EAC8_HDR[span];
    tbl = hdr & 15u;
    mul = (hdr >> 4u) & 15u;
    base = clamp(mn + (i32(hdr >> 8u) - 128), 0, 255);
  }
  var mp: u32 = 0u;
  for (var k: u32 = 0u; k < 8u; k = k + 1u) {
    if ((usedMask & (1u << k)) != 0u) {
      let v = vals[k];
      var bd: i32 = 999;
      var be: u32 = 0u;
      for (var e: u32 = 0u; e < 8u; e = e + 1u) {
        let dec = clamp(base + i32(mul) * eacModVal(tbl, e), 0, 255);
        let d = abs(dec - v);
        if (d < bd) { bd = d; be = e; }
      }
      mp |= be << (k * 3u);
    }
  }
  var hi24: u32 = 0u;
  var lo24: u32 = 0u;
  for (var x: u32 = 0u; x < 2u; x = x + 1u) {
    for (var y: u32 = 0u; y < 4u; y = y + 1u) {
      let idx = y * 4u + x;
      let ai = select((aHi >> ((idx - 8u) * 3u)) & 7u, (aLo >> (idx * 3u)) & 7u, idx < 8u);
      hi24 = (hi24 << 3u) | ((mp >> (ai * 3u)) & 7u);
    }
  }
  for (var x: u32 = 2u; x < 4u; x = x + 1u) {
    for (var y: u32 = 0u; y < 4u; y = y + 1u) {
      let idx = y * 4u + x;
      let ai = select((aHi >> ((idx - 8u) * 3u)) & 7u, (aLo >> (idx * 3u)) & 7u, idx < 8u);
      lo24 = (lo24 << 3u) | ((mp >> (ai * 3u)) & 7u);
    }
  }
  return packEac(u32(base), mul, tbl, hi24, lo24);
}

@compute @workgroup_size(8, 8)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= P.bx || gid.y >= P.by) { return; }
  if (P.gf == 1u) {
    let sIdx = P.srcWordOff + gid.y * P.srcRowWords + gid.x * 2u;
    let dIdx = P.dstWordOff + gid.y * P.dstRowWords + gid.x * 2u;
    let col = encodeColor(srcW[sIdx], srcW[sIdx + 1u], true);
    dstW[dIdx] = col.x;
    dstW[dIdx + 1u] = col.y;
  } else {
    let sIdx = P.srcWordOff + gid.y * P.srcRowWords + gid.x * 4u;
    let dIdx = P.dstWordOff + gid.y * P.dstRowWords + gid.x * 4u;
    let aw0 = srcW[sIdx];
    let aw1 = srcW[sIdx + 1u];
    let alp = select(encodeEacBc3(aw0, aw1), encodeEacBc2(aw0, aw1), P.gf == 2u);
    let col = encodeColor(srcW[sIdx + 2u], srcW[sIdx + 3u], false);
    dstW[dIdx] = alp.x;
    dstW[dIdx + 1u] = alp.y;
    dstW[dIdx + 2u] = col.x;
    dstW[dIdx + 3u] = col.y;
  }
}
`;
    return _wgslCache;
  }

  function targetFormat(gf) {
    if (gf === 1) return 'etc2-rgb8a1unorm';
    if (gf === 2 || gf === 3) return 'etc2-rgba8unorm';
    throw new Error(`bc2etc_gpu: unsupported gf ${gf}`);
  }

  function createBcToEtc(device) {
    const wgsl = buildWgsl();
    const uniformAlign = Math.max(256, (device.limits && device.limits.minUniformBufferOffsetAlignment) || 256);
    const storageAlign = Math.max(256, (device.limits && device.limits.minStorageBufferOffsetAlignment) || 256);
    const maxStorageBind = (device.limits && device.limits.maxStorageBufferBindingSize) || 134217728;

    const RING_SLOTS = 2048; // 512 KiB at 256-byte alignment: plenty for many small textures per frame
    const ringBuffer = device.createBuffer({
      label: 'bc2etc_gpu_uniform_ring',
      size: RING_SLOTS * uniformAlign,
      usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST,
    });

    const bindGroupLayout = device.createBindGroupLayout({
      label: 'bc2etc_gpu_bgl',
      entries: [
        { binding: 0, visibility: GPUShaderStage.COMPUTE, buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 32 } },
        { binding: 1, visibility: GPUShaderStage.COMPUTE, buffer: { type: 'read-only-storage' } },
        { binding: 2, visibility: GPUShaderStage.COMPUTE, buffer: { type: 'storage' } },
      ],
    });

    const pipelineLayout = device.createPipelineLayout({
      label: 'bc2etc_gpu_pl',
      bindGroupLayouts: [bindGroupLayout],
    });

    const shaderModule = device.createShaderModule({
      label: 'bc2etc_gpu_shader',
      code: wgsl,
    });

    let pipeline = null;
    const pipelineReady = device.createComputePipelineAsync({
      label: 'bc2etc_gpu_pipe',
      layout: pipelineLayout,
      compute: { module: shaderModule, entryPoint: 'main' },
    }).then((p) => {
      pipeline = p;
    });

    const paramsData = new Uint32Array(8);
    let ringSlot = 0;

    // Tiny bind-group cache (avoids recreating GPUBindGroup when caller reuses staging buffers)
    const BG_CACHE_MAX = 16;
    const bgCache = [];

    function getBindGroup(srcBuffer, srcBindOff, srcBindSize, dstBuffer, dstBindOff, dstBindSize) {
      for (let i = 0; i < bgCache.length; i++) {
        const e = bgCache[i];
        if (
          e.srcBuffer === srcBuffer && e.srcBindOff === srcBindOff && e.srcBindSize === srcBindSize &&
          e.dstBuffer === dstBuffer && e.dstBindOff === dstBindOff && e.dstBindSize === dstBindSize
        ) {
          return e.bg;
        }
      }
      const bg = device.createBindGroup({
        layout: bindGroupLayout,
        entries: [
          { binding: 0, resource: { buffer: ringBuffer, offset: 0, size: 32 } },
          { binding: 1, resource: { buffer: srcBuffer, offset: srcBindOff, size: srcBindSize } },
          { binding: 2, resource: { buffer: dstBuffer, offset: dstBindOff, size: dstBindSize } },
        ],
      });
      if (bgCache.length >= BG_CACHE_MAX) bgCache.shift();
      bgCache.push({ srcBuffer, srcBindOff, srcBindSize, dstBuffer, dstBindOff, dstBindSize, bg });
      return bg;
    }

    function convert(encoder, opts) {
      const {
        gf,
        srcBuffer,
        srcOffset = 0,
        srcBytesPerRow,
        blocksX,
        blocksY,
        dstBuffer,
        dstOffset = 0,
        dstBytesPerRow,
      } = opts;

      if (blocksX <= 0 || blocksY <= 0) return;
      if (gf !== 1 && gf !== 2 && gf !== 3) throw new Error(`bc2etc_gpu: unsupported gf ${gf}`);
      if ((srcOffset & 3) !== 0 || (dstOffset & 3) !== 0) {
        throw new Error(`bc2etc_gpu: offsets must be 4-byte aligned (src=${srcOffset}, dst=${dstOffset})`);
      }
      if ((srcBytesPerRow & 3) !== 0 || (dstBytesPerRow & 3) !== 0) {
        throw new Error(`bc2etc_gpu: bytesPerRow must be 4-byte aligned (src=${srcBytesPerRow}, dst=${dstBytesPerRow})`);
      }

      if (!pipeline) {
        pipeline = device.createComputePipeline({
          label: 'bc2etc_gpu_pipe_sync',
          layout: pipelineLayout,
          compute: { module: shaderModule, entryPoint: 'main' },
        });
      }

      const blkBytes = gf === 1 ? 8 : 16;
      const srcBindOff = srcBuffer.size <= maxStorageBind ? 0 : srcOffset - (srcOffset % storageAlign);   // whole buffer: one bind group
      const srcWordOff = (srcOffset - srcBindOff) >>> 2;
      const dstBindOff = dstBuffer.size <= maxStorageBind ? 0 : dstOffset - (dstOffset % storageAlign);
      const dstWordOff = (dstOffset - dstBindOff) >>> 2;

      const srcNeeded = (srcOffset - srcBindOff) + (blocksY - 1) * srcBytesPerRow + blocksX * blkBytes;
      const dstNeeded = (dstOffset - dstBindOff) + (blocksY - 1) * dstBytesPerRow + blocksX * blkBytes;
      const srcBindSize = srcBuffer.size <= maxStorageBind ? srcBuffer.size : Math.min(srcBuffer.size - srcBindOff, Math.max(4, (srcNeeded + 3) & ~3));
      const dstBindSize = dstBuffer.size <= maxStorageBind ? dstBuffer.size : Math.min(dstBuffer.size - dstBindOff, Math.max(4, (dstNeeded + 3) & ~3));

      if (srcBindSize > maxStorageBind || dstBindSize > maxStorageBind) {
        throw new Error(`bc2etc_gpu: binding size exceeds limit (${srcBindSize}, ${dstBindSize} > ${maxStorageBind})`);
      }

      const dynOff = ringSlot * uniformAlign;
      ringSlot = (ringSlot + 1) % RING_SLOTS;

      paramsData[0] = gf;
      paramsData[1] = blocksX;
      paramsData[2] = blocksY;
      paramsData[3] = srcBytesPerRow >>> 2;
      paramsData[4] = dstBytesPerRow >>> 2;
      paramsData[5] = srcWordOff;
      paramsData[6] = dstWordOff;
      paramsData[7] = 0;
      device.queue.writeBuffer(ringBuffer, dynOff, paramsData);

      const bg = getBindGroup(srcBuffer, srcBindOff, srcBindSize, dstBuffer, dstBindOff, dstBindSize);
      const pass = encoder.beginComputePass({ label: 'bc2etc_gpu_pass' });
      pass.setPipeline(pipeline);
      pass.setBindGroup(0, bg, [dynOff]);
      pass.dispatchWorkgroups((blocksX + 7) >>> 3, (blocksY + 7) >>> 3, 1);
      pass.end();
    }

    function destroy() {
      bgCache.length = 0;
      ringBuffer.destroy();
    }

    return { convert, pipelineReady, destroy, ringSlots: RING_SLOTS };
  }

  createBcToEtc.createBcToEtc = createBcToEtc;
  createBcToEtc.targetFormat = targetFormat;
  Object.defineProperty(createBcToEtc, 'WGSL', { get: buildWgsl, enumerable: true });

  return createBcToEtc;
});
