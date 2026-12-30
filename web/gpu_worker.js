'use strict';
// Dedicated OffscreenCanvas WebGPU worker wrapper for web/gpu.js.
// Moves WebGPU command-ring consumption, shader/pipeline compilation, occlusion-query readback and
// swapchain presentation off the browser UI main thread onto its own worker thread, waking directly
// on the shared GpuBox sequence counter (Atomics.wait / Atomics.waitAsync).
//
// Page thread:  await startGpuWorker(M, canvas, report, onFirst, opts)
// Worker side:  imports web/gpu.js and runs startGpu() on the transferred OffscreenCanvas.
// Falls back cleanly to main-thread startGpu() if OffscreenCanvas WebGPU is unavailable.

// Graphics on the page thread, with the field numbers (web/rum.js) the worker would have collected.
async function startGpuOnPage(M, canvas, report, onFirst, opts = {}) {
  const rum = globalThis.rnRum?.hookGpu();
  const gpuOpts = { ...opts };
  const setFpsCap = prepareDynamicFps(gpuOpts);
  let start = startGpu;
  if (gpuOpts.backend === 'webgl2') {
    if (typeof globalThis.startGpuGL !== 'function') {
      await new Promise((res, rej) => {
        const s = document.createElement('script');
        s.src = gpuOpts.gpuUrl || 'gpu_gl.js';
        s.onload = res;
        s.onerror = () => rej(new Error('gpu_worker.js: failed to load ' + s.src));
        document.head.append(s);
      });
    }
    start = globalThis.startGpuGL;
  }
  const gpu = await start(M, canvas, report, () => { onFirst?.(); rum?.first(); }, gpuOpts);
  gpu.setFpsCap = setFpsCap;
  return gpu;
}

// startGpu shallow-copies its options. Keep the numeric cap readable through those copies
// so the existing refresh-rate sampler picks up changes on its next window.
function prepareDynamicFps(opts) {
  if (!opts.thermalCap || typeof requestAnimationFrame !== 'function') return undefined;
  let cap = opts.fps || 0;
  opts.fps = { valueOf: () => cap };
  return fps => { cap = fps; return true; };
}

async function startGpuWorker(M, canvas, report, onFirst, opts = {}) {
  const isGl = opts.backend === 'webgl2';
  const canWorker = typeof Worker !== 'undefined' &&
    typeof SharedArrayBuffer !== 'undefined' &&
    M.HEAPU8.buffer instanceof SharedArrayBuffer &&
    typeof canvas?.transferControlToOffscreen === 'function' &&
    (isGl ? typeof WebGL2RenderingContext !== 'undefined' : (typeof navigator !== 'undefined' && !!navigator.gpu));
  if (!canWorker) {
    if (opts.noFallback) throw new Error('gpu_worker.js: OffscreenCanvas WebGPU worker unavailable');
    report('gpu_worker.js: OffscreenCanvas WebGPU worker unavailable; falling back to main thread');
    return startGpuOnPage(M, canvas, report, onFirst, opts);
  }

  // Zero-copy shared pace ring so tools/air/web_boot.mjs reads globalThis.RN_PACE on the page unchanged.
  const paceSab = new SharedArrayBuffer(4096 + 64);
  const paceIv = new Float32Array(paceSab, 0, 1024);
  const paceHdr = new Int32Array(paceSab, 4096, 4);
  globalThis.RN_PACE = {
    iv: paceIv,
    get n() { return Atomics.load(paceHdr, 0); },
    get shown() { return Atomics.load(paceHdr, 1); },
    get repeats() { return Atomics.load(paceHdr, 2); },   // screen refreshes that showed the last picture again
    get drops() { return Atomics.load(paceHdr, 3); },     // pictures replaced before any refresh showed them
  };

  // Keep a lightweight clone template in case worker WebGPU init fails after transferControlToOffscreen().
  const fallbackClone = !opts.noFallback && canvas.cloneNode ? canvas.cloneNode(false) : null;
  let off;
  try {
    off = canvas.transferControlToOffscreen();
  } catch (e) {
    if (opts.noFallback) throw e;
    report('gpu_worker.js: transferControlToOffscreen failed (' + (e?.message || e) + '); falling back to main thread');
    return startGpuOnPage(M, canvas, report, onFirst, opts);
  }

  const workerUrl = opts.workerUrl || 'gpu_worker.js';
  const gpuUrl = opts.gpuUrl || 'gpu.js';
  const worker = new Worker(workerUrl);
  let lastErrors = 0, lastPrewarming = 0, nextRpc = 1;
  const pendingRpc = new Map();

  function rpc(cmd, arg) {
    return new Promise((resolve, reject) => {
      const id = nextRpc++;
      pendingRpc.set(id, { resolve, reject });
      worker.postMessage({ type: 'rpc', id, cmd, arg });
    });
  }

  // A canvas whose GPU process died never reaches the screen again. #screen stays as the element that holds focus, pointer lock
  // and the input listeners; each new device draws on a fresh canvas laid over it (index.html .view).
  let view = null;
  function sendCanvas() {
    const c = document.createElement('canvas');
    c.className = 'view';
    c.style.cssText = canvas.style.cssText;
    view?.remove();
    canvas.after(c);
    view = c;
    const o = c.transferControlToOffscreen();
    worker.postMessage({ type: 'canvas', canvas: o }, [o]);
  }

  function sendSize() {
    if (typeof window === 'undefined' || typeof canvas.getBoundingClientRect !== 'function') return;
    const r = canvas.getBoundingClientRect();
    if (r.width > 0 && r.height > 0) {
      const dpr = Math.min(window.devicePixelRatio || 1, 3);
      worker.postMessage({ type: 'resize', pw: Math.max(1, Math.round(r.width * dpr)), ph: Math.max(1, Math.round(r.height * dpr)) });
    }
  }

  let ro = null;
  const onWinResize = () => sendSize();

  const initOk = await new Promise((resolve, reject) => {
    let settled = false;
    worker.onmessage = ({ data }) => {
      if (!data) return;
      if (data.type === 'ready') {
        if (!settled) { settled = true; resolve(true); }
      } else if (data.type === 'init_error') {
        if (!settled) { settled = true; reject(new Error(data.message || 'worker init failed')); }
      } else if (data.type === 'log') {
        report(data.text);
      } else if (data.type === 'first') {
        onFirst?.();
      } else if (data.type === 'canvas') {
        sendCanvas();
      } else if (data.type === 'rum') {
        globalThis.rnRum?.gpu(data.s);
      } else if (data.type === 'settle') {
        opts.onSettle?.(data);
      } else if (data.type === 'aspect') {
        if (canvas.dataset) { canvas.dataset.gameW = String(data.w); canvas.dataset.gameH = String(data.h); }
        if (canvas.style?.setProperty && data.h > 0) for (const c of [canvas, view]) c?.style.setProperty('--ar', String(data.w / data.h));
        sendSize();
      } else if (data.type === 'stats') {
        lastErrors = data.errors || 0;
        lastPrewarming = data.prewarming || 0;
        globalThis.RN_GPU_STATS = data.pk;
        globalThis.RN_GPU_ONPACKET?.(data.pk);
      } else if (data.type === 'rpc_ok' || data.type === 'rpc_err') {
        const p = pendingRpc.get(data.id);
        if (p) {
          pendingRpc.delete(data.id);
          if (data.type === 'rpc_ok') p.resolve(data.value);
          else p.reject(new Error(data.message || 'rpc failed'));
        }
      }
    };
    // Capture runs before boot.js's fatal worker listener. A failed script load can be a
    // non-cancelable Event. Only consume it while we can still switch to the page renderer.
    worker.addEventListener('error', e => {
      const msg = e?.message || 'gpu_worker.js error';
      if (!settled) {
        if (!opts.noFallback) { e.preventDefault(); e.stopImmediatePropagation(); }
        settled = true;
        reject(new Error(msg));
      } else {
        report('STOP gpu_worker.js: ' + msg);
      }
    }, true);

    const workerOpts = {
      pipelines: opts.pipelines,
      pipeCache: opts.pipeCache,
      pipeSeed: opts.pipeSeed,
      sceneSeed: opts.sceneSeed, sceneGuess: opts.sceneGuess,
      pipeBudget: opts.pipeBudget, bootHold: opts.bootHold,
      pipeCompileMax: opts.pipeCompileMax,
      present: opts.present, pll: opts.pll, precise: opts.precise,
      jit: !!opts.jit, jitMargin: opts.jitMargin,
      hz: opts.hz, fps: opts.fps, adaptFps: opts.adaptFps, queueTrial: opts.queueTrial, mid: opts.mid,
      toyotaShadows: opts.toyotaShadows, perf: opts.perf, thermalCap: opts.thermalCap,
      waitMode: opts.waitMode,
      reportStats: !!opts.reportStats,
      dry: !!opts.dry,
      bundle: opts.bundle, modBudget: opts.modBudget,
      lazyTex: opts.lazyTex,
      aa: opts.aa, af: opts.af, compat: !!opts.compat,
      backend: opts.backend, allowSoftware: !!opts.allowSoftware, glQueries: opts.glQueries,
      dumpUrl: opts.dumpUrl,
      feel: !!opts.feel,
      pageTimeOrigin: opts.pageTimeOrigin || 0,
    };
    worker.postMessage({
      type: 'init',
      canvas: off,
      memory: M.wasmMemory || null,
      sab: M.wasmMemory ? null : M.HEAPU8.buffer,
      boxAddr: M._rn_gpu_mailbox() >>> 0,
      paceSab,
      gpuUrl,
      opts: workerOpts,
    }, [off]);
  }).catch(async err => {
    worker.terminate();
    if (opts.noFallback) throw err;
    report('gpu_worker.js: worker WebGPU init failed (' + (err?.message || err) + '); falling back to main thread');
    let target = canvas;
    if (fallbackClone && canvas.parentNode) {
      canvas.replaceWith(fallbackClone);
      target = fallbackClone;
    }
    return { fallback: await startGpuOnPage(M, target, report, onFirst, opts) };
  });

  if (initOk && initOk.fallback) return initOk.fallback;

  if (typeof ResizeObserver !== 'undefined') {
    ro = new ResizeObserver(sendSize);
    ro.observe(canvas);
  }
  if (typeof window !== 'undefined') window.addEventListener('resize', onWinResize);
  sendSize();
  report('gpu_worker.js: OffscreenCanvas ' + (isGl ? 'WebGL2' : 'WebGPU') + ' worker active');

  return {
    worker: true,
    rawWorker: worker,
    errors: () => lastErrors,
    errorsAsync: () => rpc('status').then(s => (lastErrors = s.errors)),
    prewarming: () => lastPrewarming,
    prewarmingAsync: () => rpc('status').then(s => (lastPrewarming = s.prewarming)),
    queries: () => rpc('queries'),
    workDone: () => rpc('workDone'),
    capture: () => rpc('capture'),
    setFpsCap: fps => rpc('setFpsCap', fps),
    setCpuPressure: hot => rpc('setCpuPressure', !!hot),
    setScene: name => rpc('setScene', name),
    pipesExport: () => rpc('pipesExport'),
    seedExport: () => rpc('seedExport'),
    flushPipeCache: () => rpc('flushPipeCache'),
    cacheStats: () => rpc('cacheStats'),
    diagDump: () => rpc('diagDump'),
    feelControl: arg => rpc('feelControl', arg),
    feelDump: () => rpc('feelDump'),
    terminate: () => {
      ro?.disconnect();
      if (typeof window !== 'undefined') window.removeEventListener('resize', onWinResize);
      worker.postMessage({ type: 'rpc', id: 0, cmd: 'stop' });
      worker.terminate();
    },
  };
}
globalThis.startGpuWorker = startGpuWorker;

if (typeof WorkerGlobalScope !== 'undefined' && self instanceof WorkerGlobalScope) {
  let gpu = null, gotCanvas = null, rum = null, setFpsCap;
  self.onmessage = async ({ data }) => {
    if (!data) return;
    if (data.type === 'init') {
      try {
        importScripts('release.js');          // rnOwnName: where this release keeps its files
        if (data.opts?.backend !== 'webgl2') {
          try { importScripts(new URL('smaa_ace.js', new URL(data.gpuUrl || 'gpu.js', self.location.href)).href); } catch {}
          try { importScripts(new URL('bc2etc_gpu.js', new URL(data.gpuUrl || 'gpu.js', self.location.href)).href); } catch {}
        }
        try { importScripts('rum.js'); rum = rnRumGpu(s => self.postMessage({ type: 'rum', s })); } catch {}   // before gpu.js asks for a device
        try { importScripts('epoch_read.js'); } catch {}         // the store keeps what the epoch log's commits name (openOwnStore)
        if (data.opts?.backend !== 'webgl2') { try { importScripts('midframe.js'); } catch {} }   // pictures between two steps (light preset)
        importScripts(data.gpuUrl || 'gpu.js');
        if (data.opts?.dumpUrl) { importScripts('gpu_dump.js'); data.opts.onRawPacket = createGpuDumper(data.opts.dumpUrl); }
        if (data.opts?.dry) {
          for (const m of ['setPipeline', 'setBindGroup', 'setVertexBuffer', 'setIndexBuffer', 'setViewport',
            'setScissorRect', 'setStencilReference', 'setBlendConstant', 'draw', 'drawIndexed', 'executeBundles']) {
            if (typeof GPURenderPassEncoder !== 'undefined') GPURenderPassEncoder.prototype[m] = () => {};
          }
        }
        const buf = data.memory ? data.memory.buffer : data.sab;
        const M = {
          wasmMemory: data.memory || null,
          HEAPU8: new Uint8Array(buf),
          HEAP32: new Int32Array(buf),
          HEAPU32: new Uint32Array(buf),
          HEAPF32: new Float32Array(buf),
          _rn_gpu_mailbox: () => data.boxAddr,
        };
        if (data.opts?.reportStats) {
          globalThis.RN_GPU_ONPACKET = pk => {
            self.postMessage({ type: 'stats', pk: { ...pk }, errors: gpu ? gpu.errors() : 0, prewarming: gpu ? gpu.prewarming() : 0 });
          };
        }
        const gpuOpts = {
          ...data.opts,
          paceSab: data.paceSab,
          newCanvas: () => new Promise(ok => { gotCanvas = ok; self.postMessage({ type: 'canvas' }); }),
          onAspect: (w, h) => self.postMessage({ type: 'aspect', w, h }),
          onSettle: msg => self.postMessage({ ...msg, type: 'settle' }),
        };
        setFpsCap = prepareDynamicFps(gpuOpts);
        gpu = await startGpu(
          M,
          data.canvas,
          text => self.postMessage({ type: 'log', text }),
          () => { self.postMessage({ type: 'first' }); rum?.first(); },
          gpuOpts
        );
        self.postMessage({ type: 'ready' });
      } catch (e) {
        self.postMessage({ type: 'init_error', message: String(e?.stack || e?.message || e) });
      }
      return;
    }
    if (data.type === 'canvas') { gotCanvas?.(data.canvas); return; }
    if (data.type === 'resize') {
      gpu?.setCanvasSize(data.pw, data.ph);
      return;
    }
    if (data.type === 'rpc') {
      const { id, cmd } = data;
      try {
        if (!gpu) throw new Error('gpu not initialized');
        if (cmd === 'capture') {
          const cap = await gpu.capture();
          if (cap) self.postMessage({ type: 'rpc_ok', id, value: cap }, [cap.rgba.buffer]);
          else self.postMessage({ type: 'rpc_ok', id, value: null });
        } else if (cmd === 'setFpsCap') {
          self.postMessage({ type: 'rpc_ok', id, value: setFpsCap?.(data.arg) ?? false });
        } else if (cmd === 'setCpuPressure') {
          self.postMessage({ type: 'rpc_ok', id, value: gpu.setCpuPressure?.(data.arg) ?? false });
        } else if (cmd === 'setScene') {
          self.postMessage({ type: 'rpc_ok', id, value: await gpu.setScene?.(data.arg) });
        } else if (cmd === 'seedExport') {
          self.postMessage({ type: 'rpc_ok', id, value: await gpu.seedExport() });
        } else if (cmd === 'pipesExport') {
          self.postMessage({ type: 'rpc_ok', id, value: await gpu.pipesExport() });
        } else if (cmd === 'flushPipeCache') {
          await gpu.flushPipeCache?.();
          self.postMessage({ type: 'rpc_ok', id, value: true });
        } else if (cmd === 'cacheStats') {
          self.postMessage({ type: 'rpc_ok', id, value: gpu.cacheStats?.() || null });
        } else if (cmd === 'diagDump') {
          self.postMessage({ type: 'rpc_ok', id, value: gpu.diagDump?.() || null });
        } else if (cmd === 'feelControl') {
          self.postMessage({ type: 'rpc_ok', id, value: gpu.feelControl?.(data.arg) || null });
        } else if (cmd === 'feelDump') {
          self.postMessage({ type: 'rpc_ok', id, value: await gpu.feelDump?.() || null });
        } else if (cmd === 'status') {
          self.postMessage({ type: 'rpc_ok', id, value: { errors: gpu.errors(), prewarming: gpu.prewarming() } });
        } else if (cmd === 'workDone') {
          await gpu.device.queue.onSubmittedWorkDone();
          self.postMessage({ type: 'rpc_ok', id, value: true });
        } else if (cmd === 'queries') {
          await gpu.queries();
          self.postMessage({ type: 'rpc_ok', id, value: true });
        } else if (cmd === 'stop') {
          gpu.stop?.();
          if (id) self.postMessage({ type: 'rpc_ok', id, value: true });
        } else {
          throw new Error('unknown rpc ' + cmd);
        }
      } catch (e) {
        if (id) self.postMessage({ type: 'rpc_err', id, message: String(e?.message || e) });
      }
    }
  };
}
