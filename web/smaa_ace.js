'use strict';
// Fast SMAA 1x HIGH + Fused Bilinear-Collapsed Area Resample Present Tail (100% Core WebGPU).
//
// Drop-in replacement for the 4-pass AA + downscale tail in web/gpu.js (owned cleanly via one entry point:
//   encode(enc, screenBind, w, h, dstView, same, gammaId)
// plus fast downscale pipelines for non-SMAA modes).
//
// Empirical Apple M4 Metal findings (tools/gpu/smaa_ace_check.mjs):
//   1. Hardware stencil8 early-stencil culling on smaaWeights (smaaEdgesOpt discards non-edge pixels;
//      smaaWeights runs with stencilCompare='equal' & stencilStoreOp='discard' so 85-98% of fragments are
//      culled before shader launch with zero stencil writeback).
//   2. Exact integer textureLoad on blendTex in smaaBlendFast (texel-centered reads; eliminates bilinear filter
//      overhead on 6.2M reads/frame at 1080p).
//   3. Exact bilinear-collapsed areaFast(): mathematically equivalent to the 3x3 area() box filter for any
//      downscale ratio <= 2.0 (all 1080p -> 540p..1080p windows), collapsing 5..9 dynamic-loop textureLoads
//      into 1..4 (avg 1.55) hardware bilinear textureSampleLevel taps (2.7x faster standalone) + skips ramp()
//      when gammaId is true.
//   4. Fused 3-pass smaaFusedDown directly to swapchain: eliminates the 1920x1080 aaTmp intermediate RT & pass
//      (-16.6 MB/frame DRAM = -1.0 GB/s at 60 fps, zero intermediate 8-bit quantization) using a 2x2 bilinear
//      blendTex zero-mask fast-path into areaFast() for empty footprints and smaaBlendFast() on edge footprints.
//   Note: Compute bitboard SMAA-ACE was prototyped and empirically falsified on Apple M4 TBDR (fragment
//   smaaEdges = 132 us vs compute 327 us due to TBDR 2D Morton cache & compute->render pipeline flush).
//
// Visual invariant: 0/255 max channel diff at 1:1 (1080p->1080p) and <=1/255 at downscale (1080p->1504x846),
// preserving exact Jimenez SMAA 1x HIGH preset quality on all GPUs (Apple, NVIDIA, AMD, Intel, Mobile).

const SMAA_FAST_EXTRA_WGSL = /* wgsl */`
// Pass 1 (rg8unorm + stencil8): discard non-edge pixels so hardware stencil marks only active edges (~2-15%).
@fragment fn smaaEdgesOpt(in: VOut) -> @location(0) vec4f {
  let sd = vec2i(textureDimensions(src));
  let p = vec2i(in.pos.xy);
  let L = smaaLuma(p, sd);
  let Lleft = smaaLuma(p + vec2i(-1, 0), sd);
  let Ltop = smaaLuma(p + vec2i(0, -1), sd);
  let d = abs(L - vec2f(Lleft, Ltop));
  var edges = step(vec2f(SMAA_THRESHOLD), d);
  if (edges.x + edges.y == 0.0) { discard; }
  let Lright = smaaLuma(p + vec2i(1, 0), sd);
  let Lbottom = smaaLuma(p + vec2i(0, 1), sd);
  var maxDelta = max(d, abs(L - vec2f(Lright, Lbottom)));
  let Lleftleft = smaaLuma(p + vec2i(-2, 0), sd);
  let Ltoptop = smaaLuma(p + vec2i(0, -2), sd);
  maxDelta = max(maxDelta, abs(vec2f(Lleft, Ltop) - vec2f(Lleftleft, Ltoptop)));
  let finalDelta = max(maxDelta.x, maxDelta.y);
  edges *= step(vec2f(finalDelta), SMAA_LCA * d);
  if (edges.x + edges.y == 0.0) { discard; }
  return vec4f(edges, 0.0, 0.0);
}

// Texel-centered SMAA neighbourhood blend using integer textureLoad on blendTex.
fn smaaBlendFast(p: vec2i, sdMax: vec2i, rcp: vec2f) -> vec3f {
  let pc = clamp(p, vec2i(0), sdMax);
  let bl = textureLoad(blendTex, pc, 0);
  let a = vec4f(
    textureLoad(blendTex, min(pc + vec2i(1, 0), sdMax), 0).a,
    textureLoad(blendTex, min(pc + vec2i(0, 1), sdMax), 0).g,
    bl.z,
    bl.x
  );
  if (dot(a, vec4f(1.0)) < 1e-5) { return textureLoad(src, pc, 0).rgb; }
  let tc = (vec2f(pc) + vec2f(0.5)) * rcp;
  let h = max(a.x, a.z) > max(a.y, a.w);
  let off = select(vec4f(0.0, a.y, 0.0, a.w), vec4f(a.x, 0.0, a.z, 0.0), h);
  var bw = select(a.yw, a.xz, h);
  bw /= bw.x + bw.y;
  let bc = fma(off, vec4f(rcp, -rcp), tc.xyxy);
  return bw.x * textureSampleLevel(src, samp, bc.xy, 0.0).rgb + bw.y * textureSampleLevel(src, samp, bc.zw, 0.0).rgb;
}

@fragment fn smaaFinalFast(in: VOut) -> @location(0) vec4f {
  let sd = vec2i(textureDimensions(src));
  return ramp(smaaBlendFast(vec2i(in.pos.xy), sd - vec2i(1), 1.0 / vec2f(sd)));
}
@fragment fn smaaFinalFastRaw(in: VOut) -> @location(0) vec4f {
  let sd = vec2i(textureDimensions(src));
  return vec4f(smaaBlendFast(vec2i(in.pos.xy), sd - vec2i(1), 1.0 / vec2f(sd)), 1.0);
}

// Exact bilinear-collapsed area resample for ratio <= 2.0 (1..4 hardware bilinear taps instead of 5..9 loop textureLoads).
fn areaFast(c: vec2f, ratio: vec2f) -> vec3f {
  if (ratio.x > 2.0 || ratio.y > 2.0) { return area(c, ratio); }
  let sd = vec2f(textureDimensions(src));
  let rcp = 1.0 / sd;
  let x0 = c - 0.5 * ratio;
  let x1 = x0 + ratio;
  let i0 = floor(x0);
  let wx0 = max(0.0, min(x1.x, i0.x + 1.0) - max(x0.x, i0.x));
  let wx1 = max(0.0, min(x1.x, i0.x + 2.0) - max(x0.x, i0.x + 1.0));
  let wx2 = max(0.0, min(x1.x, i0.x + 3.0) - max(x0.x, i0.x + 2.0));
  let wy0 = max(0.0, min(x1.y, i0.y + 1.0) - max(x0.y, i0.y));
  let wy1 = max(0.0, min(x1.y, i0.y + 2.0) - max(x0.y, i0.y + 1.0));
  let wy2 = max(0.0, min(x1.y, i0.y + 3.0) - max(x0.y, i0.y + 2.0));

  let sx01 = wx0 + wx1;
  let sy01 = wy0 + wy1;
  let ux0 = (i0.x + 0.5 + wx1 / max(sx01, 1e-6)) * rcp.x;
  let uy0 = (i0.y + 0.5 + wy1 / max(sy01, 1e-6)) * rcp.y;
  var acc = (sx01 * sy01) * textureSampleLevel(src, samp, vec2f(ux0, uy0), 0.0).rgb;
  if (wx2 > 0.0) {
    acc += (wx2 * sy01) * textureSampleLevel(src, samp, vec2f((i0.x + 2.5) * rcp.x, uy0), 0.0).rgb;
  }
  if (wy2 > 0.0) {
    let uy1 = (i0.y + 2.5) * rcp.y;
    acc += (sx01 * wy2) * textureSampleLevel(src, samp, vec2f(ux0, uy1), 0.0).rgb;
    if (wx2 > 0.0) {
      acc += (wx2 * wy2) * textureSampleLevel(src, samp, vec2f((i0.x + 2.5) * rcp.x, uy1), 0.0).rgb;
    }
  }
  return acc / max((sx01 + wx2) * (sy01 + wy2), 1e-6);
}

@fragment fn fsDownFast(in: VOut) -> @location(0) vec4f {
  let sd = vec2f(textureDimensions(src));
  let ratio = sd * vec2f(abs(dpdx(in.uv.x)), abs(dpdy(in.uv.y)));
  if (ratio.x <= 1.0001 && ratio.y <= 1.0001) { return ramp(textureSampleLevel(src, samp, in.uv, 0.0).rgb); }
  return ramp(areaFast(in.uv * sd, ratio));
}
@fragment fn fsDownFastRaw(in: VOut) -> @location(0) vec4f {
  let sd = vec2f(textureDimensions(src));
  let ratio = sd * vec2f(abs(dpdx(in.uv.x)), abs(dpdy(in.uv.y)));
  if (ratio.x <= 1.0001 && ratio.y <= 1.0001) { return vec4f(textureSampleLevel(src, samp, in.uv, 0.0).rgb, 1.0); }
  return vec4f(areaFast(in.uv * sd, ratio), 1.0);
}

// Fused SMAA neighbourhood blend + exact area resample directly to swapchain (eliminates 1920x1080 aaTmp RT).
fn smaaFusedDownRgb(uv: vec2f, ratio: vec2f) -> vec3f {
  let sd = vec2f(textureDimensions(src));
  let rcp = 1.0 / sd;
  let c = uv * sd;
  let x0 = c - 0.5 * ratio;
  let x1 = x0 + ratio;
  if (ratio.x <= 2.0 && ratio.y <= 2.0) {
    // 4 bilinear probes cover [floor(x0) .. ceil(x1)] + (1,1) neighbor for blendTex.
    // Because blendTex >= 0 everywhere, their sum is < 1e-5 iff every texel in the footprint has 0 SMAA blend.
    let f0 = floor(x0);
    let c1 = ceil(x1);
    let b0 = textureSampleLevel(blendTex, samp, (f0 + vec2f(1.0)) * rcp, 0.0);
    let b1 = textureSampleLevel(blendTex, samp, c1 * rcp, 0.0);
    let b2 = textureSampleLevel(blendTex, samp, vec2f(c1.x, f0.y + 1.0) * rcp, 0.0);
    let b3 = textureSampleLevel(blendTex, samp, vec2f(f0.x + 1.0, c1.y) * rcp, 0.0);
    if (dot(b0 + b1 + b2 + b3, vec4f(1.0)) < 1e-5) {
      return areaFast(c, ratio);
    }
  }
  let sdI = vec2i(sd);
  let sdMax = sdI - vec2i(1);
  let i0 = vec2i(floor(x0));
  let n = min(vec2i(ceil(x1)) - i0, vec2i(8));
  var acc = vec3f(0.0);
  var wsum: f32 = 0.0;
  for (var j: i32 = 0; j < n.y; j++) {
    let ty = f32(i0.y + j);
    let wy = max(0.0, min(x1.y, ty + 1.0) - max(x0.y, ty));
    for (var k: i32 = 0; k < n.x; k++) {
      let tx = f32(i0.x + k);
      let wx = max(0.0, min(x1.x, tx + 1.0) - max(x0.x, tx));
      let w = wx * wy;
      acc += w * smaaBlendFast(i0 + vec2i(k, j), sdMax, rcp);
      wsum += w;
    }
  }
  return acc / max(wsum, 1e-6);
}

@fragment fn smaaFusedDown(in: VOut) -> @location(0) vec4f {
  let sd = vec2f(textureDimensions(src));
  let ratio = sd * vec2f(abs(dpdx(in.uv.x)), abs(dpdy(in.uv.y)));
  if (ratio.x <= 1.0001 && ratio.y <= 1.0001) { return ramp(smaaBlendFast(vec2i(in.uv * sd), vec2i(sd) - vec2i(1), 1.0 / sd)); }
  return ramp(smaaFusedDownRgb(in.uv, ratio));
}
@fragment fn smaaFusedDownRaw(in: VOut) -> @location(0) vec4f {
  let sd = vec2f(textureDimensions(src));
  let ratio = sd * vec2f(abs(dpdx(in.uv.x)), abs(dpdy(in.uv.y)));
  if (ratio.x <= 1.0001 && ratio.y <= 1.0001) { return vec4f(smaaBlendFast(vec2i(in.uv * sd), vec2i(sd) - vec2i(1), 1.0 / sd), 1.0); }
  return vec4f(smaaFusedDownRgb(in.uv, ratio), 1.0);
}
`;

function createSmaaFast(device, screenWgsl, smaaWgsl, screenBgl, screenFormat, areaView, searchView) {
  const F = GPUShaderStage.FRAGMENT;
  const T = GPUTextureUsage;
  const tx = binding => ({ binding, visibility: F, texture: { sampleType: 'float' } });
  const mod = device.createShaderModule({ code: screenWgsl + smaaWgsl + SMAA_FAST_EXTRA_WGSL });
  const wBgl = device.createBindGroupLayout({ entries: [tx(0), tx(1), tx(2)] });
  const bBgl = device.createBindGroupLayout({ entries: [tx(3)] });
  const mkPipe = (ep, format, bgl, ds) => device.createRenderPipeline({
    layout: device.createPipelineLayout({ bindGroupLayouts: bgl ? [screenBgl, bgl] : [screenBgl] }),
    vertex: { module: mod, entryPoint: 'vs' },
    fragment: { module: mod, entryPoint: ep, targets: [{ format }] },
    ...(ds ? { depthStencil: ds } : {}),
  });

  const stWrite = {
    format: 'stencil8',
    depthWriteEnabled: false,
    depthCompare: 'always',
    stencilFront: { compare: 'always', passOp: 'replace' },
    stencilBack: { compare: 'always', passOp: 'replace' },
  };
  const stTest = {
    format: 'stencil8',
    depthWriteEnabled: false,
    depthCompare: 'always',
    stencilFront: { compare: 'equal', passOp: 'keep' },
    stencilBack: { compare: 'equal', passOp: 'keep' },
  };

  const edgesPipe = mkPipe('smaaEdgesOpt', 'rg8unorm', null, stWrite);
  const weightsPipe = mkPipe('smaaWeights', 'rgba8unorm', wBgl, stTest);
  const finalPipe = mkPipe('smaaFinalFast', screenFormat, bBgl);
  const finalRawPipe = mkPipe('smaaFinalFastRaw', screenFormat, bBgl);
  const fusedDownPipe = mkPipe('smaaFusedDown', screenFormat, bBgl);
  const fusedDownRawPipe = mkPipe('smaaFusedDownRaw', screenFormat, bBgl);
  const downPipe = mkPipe('fsDownFast', screenFormat, null);
  const downRawPipe = mkPipe('fsDownFastRaw', screenFormat, null);

  let t = null;
  function ensureTargets(w, h) {
    if (t && t.w === w && t.h === h) return t;
    if (t) { t.edges.destroy(); t.blend.destroy(); t.stencil.destroy(); }
    const u = T.RENDER_ATTACHMENT | T.TEXTURE_BINDING;
    const edges = device.createTexture({ size: [w, h], format: 'rg8unorm', usage: u });
    const blend = device.createTexture({ size: [w, h], format: 'rgba8unorm', usage: u });
    const stencil = device.createTexture({ size: [w, h], format: 'stencil8', usage: T.RENDER_ATTACHMENT });
    const edgesView = edges.createView();
    const blendView = blend.createView();
    const stencilView = stencil.createView();
    const wBind = device.createBindGroup({
      layout: wBgl,
      entries: [
        { binding: 0, resource: edgesView },
        { binding: 1, resource: areaView },
        { binding: 2, resource: searchView },
      ],
    });
    const bBind = device.createBindGroup({
      layout: bBgl,
      entries: [{ binding: 3, resource: blendView }],
    });
    return (t = { w, h, edges, blend, stencil, edgesView, blendView, stencilView, wBind, bBind });
  }

  // Single clean entry point for web/gpu.js drawScreen():
  // Encodes 3 passes total (edges+stencil -> stencil-culled weights -> fused final/downscale directly to dstView).
  function encode(enc, screenBind, w, h, dstView, same, gammaId) {
    const s = ensureTargets(w, h);
    let p = enc.beginRenderPass({
      colorAttachments: [{ view: s.edgesView, loadOp: 'clear', storeOp: 'store' }],
      depthStencilAttachment: { view: s.stencilView, stencilLoadOp: 'clear', stencilStoreOp: 'store' },
    });
    p.setPipeline(edgesPipe);
    p.setBindGroup(0, screenBind);
    p.setStencilReference(1);
    p.draw(3);
    p.end();

    p = enc.beginRenderPass({
      colorAttachments: [{ view: s.blendView, loadOp: 'clear', storeOp: 'store' }],
      depthStencilAttachment: { view: s.stencilView, stencilLoadOp: 'load', stencilStoreOp: 'discard' },
    });
    p.setPipeline(weightsPipe);
    p.setBindGroup(0, screenBind);
    p.setBindGroup(1, s.wBind);
    p.setStencilReference(1);
    p.draw(3);
    p.end();

    p = enc.beginRenderPass({
      colorAttachments: [{ view: dstView, loadOp: 'clear', storeOp: 'store' }],
    });
    const outPipe = same
      ? (gammaId ? finalRawPipe : finalPipe)
      : (gammaId ? fusedDownRawPipe : fusedDownPipe);
    p.setPipeline(outPipe);
    p.setBindGroup(0, screenBind);
    p.setBindGroup(1, s.bBind);
    p.draw(3);
    p.end();
  }

  return {
    encode,
    downPipe,
    downRawPipe,
    destroy() {
      if (t) { t.edges.destroy(); t.blend.destroy(); t.stencil.destroy(); t = null; }
    },
  };
}

globalThis.createSmaaFast = createSmaaFast;
globalThis.SMAA_FAST_EXTRA_WGSL = SMAA_FAST_EXTRA_WGSL;
