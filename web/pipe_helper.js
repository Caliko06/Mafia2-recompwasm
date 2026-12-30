'use strict';
// Compiles the game's pipelines away from the frames, for Safari up to 27.2 (bugs.webkit.org 324043): there a compile runs on the
// queue that also carries every submit, one queue per navigator.gpu. This worker has its own, so nothing the player sees waits here.
// Its pipelines are thrown away: what stays is Metal's compiled code, shared by the whole GPU process, and the renderer's own create
// of the same pipeline then takes about 5 ms instead of about 450 ms on an iPhone. web/gpu.js createPipe is the other half.
// In: {features, limits} once, then {id, desc}, one at a time. Out: {id, ms} or {dead: reason}.
// Every shader it has seen stays in WebKit's GPU process, 479 MB for the whole seed, so it changes its device every LIFE pipelines and drops it
// when idle. destroy() alone frees nothing until this worker collects garbage, and it makes too little to ever do so (498 MB): the empty buffers
// in drop() are only a size the collector counts, never touched memory, and bring it on. 51 MB (tools/phone/helper_memory.mjs).
// It never ends itself for that: WebKit builds with an inspector attached (Playwright's) kill the tab when a worker that has
// a device ends (GPUDevice::contextDestroyed; not in the safari-7625 branch, which players have).
const LIFE = 20, IDLE_MS = 5000;
let setup = null, ready = null, made = 0, idle = 0;
const layouts = new Map(), modules = new Map();
const dead = e => { postMessage({ dead: String(e?.message || e).slice(0, 160) }); close(); };
async function open({ features, limits }) {
  const adapter = await navigator.gpu?.requestAdapter();
  if (!adapter) throw new Error('no adapter');
  const device = await adapter.requestDevice({ requiredFeatures: features, requiredLimits: limits });
  device.lost.then(i => { if (i.reason !== 'destroyed') dead(`device lost: ${i.message}`); });
  device.addEventListener('uncapturederror', e => e.preventDefault?.());      // the renderer's own create reports a bad pipeline
  return device;
}
async function drop() {
  const old = ready; ready = null; made = 0; layouts.clear(); modules.clear();
  try { (await old)?.destroy(); } catch {}
  for (let i = 0; i < 4; i++) new ArrayBuffer(16 << 20);
}
const memo = (map, key, make) => { let v = map.get(key); if (!v) map.set(key, v = make()); return v; };
onmessage = async ({ data }) => {
  try {
    if (!setup) { ready = open(setup = data); await ready; return; }
    clearTimeout(idle);
    const { id, desc } = data, t0 = performance.now();
    if (made++ >= LIFE) { await drop(); made = 1; }
    const device = await (ready ||= open(setup));
    const module = code => memo(modules, code, () => device.createShaderModule({ code }));
    const layout = memo(layouts, JSON.stringify(desc.layout), () => device.createPipelineLayout({
      bindGroupLayouts: desc.layout.map(entries => device.createBindGroupLayout({ entries })) }));
    const stage = s => s && { ...s, module: module(s.module) };
    try { await device.createRenderPipelineAsync({ ...desc, layout, vertex: stage(desc.vertex), fragment: stage(desc.fragment) }); } catch {}
    postMessage({ id, ms: performance.now() - t0 });
    clearTimeout(idle); idle = setTimeout(drop, IDLE_MS);
  } catch (e) { dead(e); }
};
