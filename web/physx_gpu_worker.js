'use strict';
// Dedicated WebGPU Compute Worker for Mafia II Hardware PhysX (CUDA 3.0 -> WebGPU).
// Page side:  await startPhysxGpuWorker(M, report, opts)
// Worker side: owns its own GPUDevice, a single 64 MiB flat storage buffer mirroring CUDA device
//              memory (base 0xd0000000), and consumes the SAB command ring exposed by _rn_physx_gpu_ring.

// Ring control block (Int32 indices at ringBase):
const PG_MAGIC       = 0;
const PG_VERSION     = 1;
const PG_READY       = 2;  // 0=init, 1=ready, 2=failed
const PG_CMD_HEAD    = 3;  // written by guest (monotonic command count)
const PG_CMD_TAIL    = 4;  // written by worker
const PG_SYNC_REQ    = 5;  // written by guest on cudaThreadSynchronize
const PG_SYNC_DONE   = 6;  // written by worker when sync_req complete + D2H copied
const PG_DEV_BASE    = 7;  // e.g. 0xd0000000
const PG_DEV_SIZE    = 8;  // e.g. 64 MiB
const PG_RING_CAP    = 9;  // 1024
const PG_ENTRY_BYTES = 10; // 96 (24 u32)
const PG_DISPATCHES  = 11;
const PG_D2H_COPIES  = 12;
const PG_D2H_BYTES   = 13;
const PG_H2D_BYTES   = 14;
const PG_ERRS        = 15;

const PG_CTRL_BYTES = 64;
const PG_ENTRY_WORDS = 24;

// Command opcodes (must match host/mafia.c)
const OP_ALLOC  = 1;
const OP_MEMSET = 2;
const OP_H2D    = 3;
const OP_D2H    = 4;
const OP_D2D    = 5;
const OP_LAUNCH = 6;
const OP_SYNC   = 7;

// ---- Page thread entry point ----
async function startPhysxGpuWorker(M, report, opts = {}) {
  if (typeof SharedArrayBuffer === 'undefined' || !(M.HEAPU8.buffer instanceof SharedArrayBuffer)) {
    report('physx-gpu: SharedArrayBuffer unavailable');
    return null;
  }
  if (typeof M._rn_physx_gpu_ring !== 'function') {
    report('physx-gpu: _rn_physx_gpu_ring export missing from WASM');
    return null;
  }
  const ringBase = M._rn_physx_gpu_ring() >>> 0;
  if (!ringBase) {
    report('physx-gpu: _rn_physx_gpu_ring returned 0');
    return null;
  }
  // Whatever goes wrong before the worker answers, the state must leave 0: guest threads wait on it (host/mafia.c).
  const state = new Int32Array(M.HEAPU8.buffer, ringBase, 16);
  const failed = () => { if (Atomics.compareExchange(state, PG_READY, 0, 2) === 0) Atomics.notify(state, PG_READY); };
  const dumpEnabled = Boolean(opts.dump);
  const dumpStep = Number(opts.dumpStep || 0) || 0;
  const profEnabled = Boolean(opts.prof);
  if (dumpEnabled) globalThis.RN_PHYSX_GPU_DUMPS = [];

  let worker;
  try { worker = new Worker('physx_gpu_worker.js'); } catch (e) { failed(); throw e; }
  await new Promise((resolve, reject) => {
    let settled = false;
    worker.onmessage = ({ data }) => {
      if (!data) return;
      if (data.type === 'log') {
        report(data.text);
      } else if (data.type === 'dump') {
        if (!Array.isArray(globalThis.RN_PHYSX_GPU_DUMPS)) globalThis.RN_PHYSX_GPU_DUMPS = [];
        globalThis.RN_PHYSX_GPU_DUMPS.push(data.record);
      } else if (data.type === 'dump_complete') {
        const payload = JSON.stringify({
          schema: 'mafia2-physx-gpu-dump-v1',
          devBase: data.devBase,
          devSize: data.devSize,
          launches: globalThis.RN_PHYSX_GPU_DUMPS || [],
        });
        const bytes = new TextEncoder().encode(payload);
        if (typeof M.rnSave === 'function') {
          try {
            M.rnSave('PUT', 'physx_gpu_dump.json', false, bytes);
            report(`physx-gpu-dump: saved physx_gpu_dump.json (${bytes.byteLength} bytes, ${(globalThis.RN_PHYSX_GPU_DUMPS || []).length} launches)`);
          } catch (e) {
            report('physx-gpu-dump: save failed: ' + (e?.message || e));
          }
        } else {
          fetch('/save/physx_gpu_dump.json', { method: 'PUT', body: bytes }).then(r => {
            report(`physx-gpu-dump: uploaded /save/physx_gpu_dump.json status=${r.status} (${bytes.byteLength} bytes, ${(globalThis.RN_PHYSX_GPU_DUMPS || []).length} launches)`);
          }).catch(e => {
            report(`physx-gpu-dump: complete in window.RN_PHYSX_GPU_DUMPS (upload err: ${e?.message || e})`);
          });
        }
      } else if (data.type === 'ready') {
        if (!settled) { settled = true; resolve(); }
      } else if (data.type === 'init_error') {
        report('physx-gpu: init error: ' + data.message);
        if (!settled) { settled = true; reject(new Error(data.message)); }
      }
    };
    worker.onerror = e => {
      const msg = e?.message || 'physx_gpu_worker error';
      report('physx-gpu: worker error: ' + msg);
      failed();
      if (!settled) { settled = true; reject(new Error(msg)); }
    };
    worker.postMessage({
      type: 'init',
      sab: M.HEAPU8.buffer,
      ringBase,
      dump: dumpEnabled,
      dumpStep,
      prof: profEnabled,
    });
  }).catch(e => {
    report('physx-gpu: failed to start worker: ' + (e?.message || e));
    failed();
    throw e;
  });
  return worker;
}

// ---- Worker thread execution ----
if (typeof window === 'undefined' && typeof importScripts === 'function') {
  const postLog = text => self.postMessage({ type: 'log', text });

  let sab = null, ctrl = null, ringU32 = null, sabU8 = null;
  let ringCap = 1024;
  let devBase = 0xd0000000 >>> 0;
  let devSize = 64 * 1024 * 1024;
  let dumpEnabled = false;
  let dumpStep = 0;
  let profEnabled = false;

  let device = null, lostP = null;        // lostP rejects when the device is lost: a pending mapAsync of a dead GPU process never settles
  let devBuf = null;
  let paramBuf = null;
  let uploadBuf = null;
  let uploadCap = 4 * 1024 * 1024;
  let uploadCpu = new Uint8Array(uploadCap);
  let stagingBuf = null;
  let stagingCap = 4 * 1024 * 1024;
  let bindGroupLayout = null;
  let bindGroup = null;
  let hasTimestamp = false;
  let tsQuerySet = null;
  let tsResolveBuf = null;
  const TS_MAX_PASSES = 32;

  const PARAM_SLOT_BYTES = 512; // 400 B struct Params, 256-byte aligned
  const PARAM_SLOT_WORDS = PARAM_SLOT_BYTES >>> 2;
  const MAX_DISPATCHES_PER_BATCH = 512;
  const paramCpu = new Uint32Array(PARAM_SLOT_WORDS * MAX_DISPATCHES_PER_BATCH);

  const pipelines = new Map();   // kid -> { pipe, name, wg, params }
  const argWords = new Uint32Array(16); // reused per launch: no per-launch Array allocation/GC in heavy APEX fights

  // Track written device ranges [start, end) for RN_PHYSX_GPU_DUMP=1
  let touchedRanges = [];
  function recordRange(off, sz) {
    if (!dumpEnabled || sz === 0) return;
    const s = off & ~3;
    const e = Math.min(devSize, (off + sz + 3) & ~3);
    if (e <= s) return;
    touchedRanges.push([s, e]);
    if (touchedRanges.length > 64) touchedRanges = mergeRanges(touchedRanges);
  }
  function mergeRanges(list) {
    if (list.length <= 1) return list.slice();
    const sorted = list.slice().sort((a, b) => a[0] - b[0]);
    const out = [sorted[0].slice()];
    for (let i = 1; i < sorted.length; i++) {
      const cur = sorted[i], prev = out[out.length - 1];
      if (cur[0] <= prev[1] + 64) {
        if (cur[1] > prev[1]) prev[1] = cur[1];
      } else {
        out.push(cur.slice());
      }
    }
    return out;
  }
  function u8ToB64(u8) {
    let s = '';
    const CHUNK = 0x8000;
    for (let i = 0; i < u8.length; i += CHUNK) {
      s += String.fromCharCode.apply(null, u8.subarray(i, Math.min(i + CHUNK, u8.length)));
    }
    return btoa(s);
  }
  function wordsToHex(arr, nBytes) {
    const u8 = new Uint8Array(arr.buffer, arr.byteOffset, nBytes);
    let out = '';
    for (let i = 0; i < nBytes; i++) out += u8[i].toString(16).padStart(2, '0');
    return out;
  }

  async function readDevRanges(ranges) {
    const merged = mergeRanges(ranges);
    let total = 0;
    for (const [s, e] of merged) total += (e - s);
    if (total === 0) return [];
    const cap = Math.min(total, 16 * 1024 * 1024);
    const rb = device.createBuffer({
      size: cap,
      usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST,
    });
    const enc = device.createCommandEncoder({ label: 'physx_dump_rb' });
    const slices = [];
    let pos = 0;
    for (const [s, e] of merged) {
      const len = e - s;
      if (pos + len > cap) break;
      enc.copyBufferToBuffer(devBuf, s, rb, pos, len);
      slices.push({ off: s, len, pos });
      pos += len;
    }
    device.queue.submit([enc.finish()]);
    await rb.mapAsync(GPUMapMode.READ, 0, pos);
    const mapped = new Uint8Array(rb.getMappedRange(0, pos));
    const res = slices.map(sl => ({
      off: sl.off,
      len: sl.len,
      data: mapped.slice(sl.pos, sl.pos + sl.len),
    }));
    rb.unmap();
    rb.destroy();
    return res;
  }

  async function initGpu(msg) {
    sab = msg.sab;
    dumpEnabled = Boolean(msg.dump);
    dumpStep = Number(msg.dumpStep || 0) || 0;
    profEnabled = Boolean(msg.prof);
    const ringBase = msg.ringBase >>> 0;
    ctrl = new Int32Array(sab, ringBase, 16);
    sabU8 = new Uint8Array(sab);
    ringCap = Atomics.load(ctrl, PG_RING_CAP) || 1024;
    ringU32 = new Uint32Array(sab, ringBase + PG_CTRL_BYTES, ringCap * PG_ENTRY_WORDS);

    importScripts('physx_kernels.js');
    await openDevice();
    self.postMessage({ type: 'ready' });
    // A lost device (GPU process crash, driver reset) rejects the readback of the step it was running: open a new one and go on.
    // Its memory starts at zero, as after a Quick Resume; the step in flight keeps the previous results.
    for (;;) {
      try { await runLoop(); } catch (e) { postLog('physx-gpu: device lost: ' + (e?.message || e)); }
      Atomics.store(ctrl, PG_READY, 0);             // the game's pushes wait for the new device (host/mafia.c physx_ring_wait_ready)
      for (let tries = 0; ; tries++) {
        try { await openDevice(); break; } catch (e) {
          if (tries >= 600 || Atomics.load(ctrl, PG_READY) === 2) throw e;                // as long as web/gpu.js startGpu waits
          await new Promise(f => setTimeout(f, 250));
        }
      }
    }
  }

  let opened = false;
  async function openDevice() {
    pipelines.clear();
    if (!navigator.gpu) throw new Error('navigator.gpu unavailable in worker');
    const ask = async o => { try { return await navigator.gpu.requestAdapter(o); } catch { return null; } };
    const adapter = await ask({ powerPreference: 'high-performance' }) || await ask() || await ask({ featureLevel: 'compatibility' });
    if (!adapter) throw new Error('requestAdapter returned null');
    postLog('physx-gpu: adapter');

    const wantStorage = Math.min(adapter.limits.maxStorageBufferBindingSize || (128 << 20), 128 << 20);
    const wantBuf = Math.min(adapter.limits.maxBufferSize || (256 << 20), 256 << 20);
    const wantShm = Math.min(adapter.limits.maxComputeWorkgroupStorageSize || 16384, 32768);
    hasTimestamp = profEnabled && adapter.features.has('timestamp-query');
    device = await adapter.requestDevice({
      requiredFeatures: hasTimestamp ? ['timestamp-query'] : [],
      requiredLimits: {
        maxStorageBufferBindingSize: wantStorage,
        maxBufferSize: wantBuf,
        maxComputeWorkgroupStorageSize: wantShm,
        // The fluid kernels run 256-wide workgroups: the core default, which compatibility devices must ask for.
        maxComputeWorkgroupSizeX: Math.min(adapter.limits.maxComputeWorkgroupSizeX, 256),
        maxComputeInvocationsPerWorkgroup: Math.min(adapter.limits.maxComputeInvocationsPerWorkgroup, 256),
      },
    });
    lostP = device.lost.then(i => { throw new Error(`${i.reason} ${i.message}`); });
    lostP.catch(() => {});
    if (hasTimestamp) {
      tsQuerySet = device.createQuerySet({ type: 'timestamp', count: TS_MAX_PASSES * 2 });
      tsResolveBuf = device.createBuffer({
        label: 'physx_ts_resolve',
        size: TS_MAX_PASSES * 16,
        usage: GPUBufferUsage.QUERY_RESOLVE | GPUBufferUsage.COPY_SRC,
      });
    }
    device.onuncapturederror = ev => {
      const n = Atomics.add(ctrl, PG_ERRS, 1) + 1;
      if (n <= 10) postLog('physx-gpu: WebGPU error: ' + (ev.error?.message || String(ev.error)));
    };

    devBuf = device.createBuffer({
      label: 'physx_dev_64m',
      size: devSize,
      usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
    });
    paramBuf = device.createBuffer({
      label: 'physx_params',
      size: PARAM_SLOT_BYTES * MAX_DISPATCHES_PER_BATCH,
      usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST,
    });
    uploadBuf = device.createBuffer({
      label: 'physx_h2d_upload',
      size: uploadCap,
      usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
    });
    stagingBuf = device.createBuffer({
      label: 'physx_d2h_staging',
      size: stagingCap,
      usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST,
    });

    bindGroupLayout = device.createBindGroupLayout({
      entries: [
        {
          binding: 0,
          visibility: GPUShaderStage.COMPUTE,
          buffer: { type: 'uniform', hasDynamicOffset: true, minBindingSize: 400 },
        },
        {
          binding: 1,
          visibility: GPUShaderStage.COMPUTE,
          buffer: { type: 'storage' },
        },
      ],
    });
    const pipeLayout = device.createPipelineLayout({ bindGroupLayouts: [bindGroupLayout] });
    bindGroup = device.createBindGroup({
      layout: bindGroupLayout,
      entries: [
        { binding: 0, resource: { buffer: paramBuf, offset: 0, size: 400 } },
        { binding: 1, resource: { buffer: devBuf, offset: 0, size: devSize } },
      ],
    });

    const ks = globalThis.PHYSX_CUDA_KERNELS || {};
    let compiled = 0, failed = 0;
    const t0 = performance.now();
    // All kernels at once: a first run on a machine has a cold shader cache (MacBook Air M5: over 39 s one by one, and
    // boot waits for this). createComputePipelineAsync rejects with the compile error, so no error scopes are needed.
    await Promise.all(Object.entries(ks).map(async ([kStr, k]) => {
      const kid = Number(kStr), t = performance.now();
      try {
        const pipe = await device.createComputePipelineAsync({
          label: k.name,
          layout: pipeLayout,
          compute: { module: device.createShaderModule({ label: k.name, code: k.wgsl }), entryPoint: k.entry },
        });
        pipelines.set(kid, { pipe, name: k.name, wg: k.wg, params: k.params || [] });
        compiled++;
        postLog(`physx-gpu: kernel #${kid} ${k.name} ready after ${(performance.now() - t).toFixed(0)} ms`);
      } catch (e) {
        failed++;
        postLog(`physx-gpu: kernel #${kid} ${k.name} compile FAILED: ${e?.message || e}`);
      }
    }));
    postLog(`physx-gpu: WebGPU worker ready in ${(performance.now() - t0).toFixed(1)} ms (${compiled} compiled, ${failed} failed, devBuf=${devSize >> 20} MiB, shmLimit=${wantShm}, tsQuery=${hasTimestamp}, dump=${dumpEnabled})`);
    if (failed && !compiled) throw new Error('no PhysX kernel compiled');
    // Steps pushed to a lost device are dropped and their syncs answered. The first device keeps what waits for it: the arena.
    const first = !opened, head = Atomics.load(ctrl, first ? PG_CMD_TAIL : PG_CMD_HEAD);
    opened = true;
    for (let t = Atomics.load(ctrl, PG_CMD_TAIL); t !== head; t = (t + 1) | 0) {
      const e = ((t >>> 0) & (ringCap - 1)) * PG_ENTRY_WORDS;
      if (ringU32[e] === OP_SYNC) { Atomics.store(ctrl, PG_SYNC_DONE, ringU32[e + 1] | 0); Atomics.notify(ctrl, PG_SYNC_DONE); }
    }
    Atomics.store(ctrl, PG_CMD_TAIL, head);
    // Given up on (host/mafia.c 180 s, page onerror): the game has dropped steps since, so coming back would write wrong results into it.
    if (Atomics.compareExchange(ctrl, PG_READY, 0, 1) === 2) throw new Error('ready too late: the game goes on without it');
    Atomics.notify(ctrl, PG_READY);
  }

  function ensureUpload(need) {
    if (need <= uploadCap) return;
    let next = uploadCap;
    while (next < need) next *= 2;
    uploadBuf.destroy();
    uploadBuf = device.createBuffer({
      label: 'physx_h2d_upload',
      size: next,
      usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
    });
    const nextCpu = new Uint8Array(next);
    nextCpu.set(uploadCpu, 0);
    uploadCpu = nextCpu;
    uploadCap = next;
  }

  function ensureStaging(need) {
    if (need <= stagingCap) return;
    let next = stagingCap;
    while (next < need) next *= 2;
    stagingBuf.destroy();
    stagingBuf = device.createBuffer({
      label: 'physx_d2h_staging',
      size: next,
      usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST,
    });
    stagingCap = next;
  }

  async function runLoop() {
    let tail = Atomics.load(ctrl, PG_CMD_TAIL) >>> 0;
    let encoder = null;
    let activePass = null;
    let encHasWork = false;
    let paramSlot = 0;
    let uploadUsed = 0;
    let pendingD2H = [];
    let stgUsed = 0;
    let tsPassCount = 0;
    let batchDispatches = 0;
    let batchH2D = 0;
    let batchD2H = 0;
    let batchH2DStageMs = 0;
    let batchKernels = {};
    let totalSyncs = 0;
    let activeSteps = 0;
    let dumpSent = false;
    let totalDispatches = 0;
    let totalD2HCopies = 0;
    let totalD2HBytes = 0;
    let totalH2DBytes = 0;
    let firstDispatchLogged = false;
    let firstD2HLogged = false;

    // Per-step decomposition arrays (active steps only)
    const allSyncDt = [];
    const allH2DWriteMs = [];
    const allSubmitWorkMs = [];
    const allMapResolveMs = [];
    const allD2HCopyMs = [];
    const allGpuExecMs = [];
    const allNoopCtrlDt = [];

    // Per-range H2D profiler keyed by devOff: counts total bytes & unchanged step-to-step bytes
    const h2dRangeStats = new Map();
    function profileH2D(devOff, guestVa, sz) {
      let rec = h2dRangeStats.get(devOff);
      if (!rec) {
        rec = {
          devOff, guestVa, calls: 0, bytes: 0, minSz: sz, maxSz: sz,
          unchangedCalls: 0, unchangedBytes: 0, prev: null,
        };
        h2dRangeStats.set(devOff, rec);
      }
      rec.calls++;
      rec.bytes += sz;
      if (sz < rec.minSz) rec.minSz = sz;
      if (sz > rec.maxSz) rec.maxSz = sz;
      if (rec.prev && rec.prev.length === sz) {
        const prev = rec.prev;
        let same = 0;
        if ((guestVa & 3) === 0 && (sz & 3) === 0) {
          const cur32 = new Uint32Array(sab, guestVa, sz >>> 2);
          const prv32 = new Uint32Array(prev.buffer, prev.byteOffset, sz >>> 2);
          for (let i = 0; i < cur32.length; i++) if (cur32[i] === prv32[i]) same += 4;
        } else {
          for (let i = 0; i < sz; i++) if (sabU8[guestVa + i] === prev[i]) same++;
        }
        if (same === sz) rec.unchangedCalls++;
        rec.unchangedBytes += same;
        prev.set(sabU8.subarray(guestVa, guestVa + sz));
      } else {
        rec.prev = sabU8.slice(guestVa, guestVa + sz);
      }
    }

    function pct(arr, p) {
      if (!arr.length) return 0;
      const s = arr.slice().sort((a, b) => a - b);
      return s[Math.min(s.length - 1, Math.floor(s.length * p))];
    }

    const ensureEnc = () => {
      if (!encoder) encoder = device.createCommandEncoder({ label: 'physx_batch' });
    };
    const endPass = () => {
      if (activePass) {
        activePass.end();
        activePass = null;
      }
    };
    const ensurePass = () => {
      ensureEnc();
      if (!activePass) {
        if (hasTimestamp && tsPassCount < TS_MAX_PASSES) {
          const idx = tsPassCount++;
          activePass = encoder.beginComputePass({
            label: 'physx_compute',
            timestampWrites: {
              querySet: tsQuerySet,
              beginningOfPassWriteIndex: idx * 2,
              endOfPassWriteIndex: idx * 2 + 1,
            },
          });
        } else {
          activePass = encoder.beginComputePass({ label: 'physx_compute' });
        }
      }
    };
    const flushEnc = () => {
      endPass();
      if (uploadUsed > 0) {
        const tw = performance.now();
        device.queue.writeBuffer(uploadBuf, 0, uploadCpu, 0, uploadUsed);
        batchH2DStageMs += performance.now() - tw;
        uploadUsed = 0;
      }
      if (paramSlot > 0) {
        device.queue.writeBuffer(paramBuf, 0, paramCpu, 0, paramSlot * PARAM_SLOT_WORDS);
        paramSlot = 0;
      }
      if (encoder && encHasWork) {
        device.queue.submit([encoder.finish()]);
      }
      encoder = null;
      encHasWork = false;
      tsPassCount = 0;
    };

    for (;;) {
      let head = Atomics.load(ctrl, PG_CMD_HEAD) >>> 0;
      if (tail === head) {
        // Tickless idle: every CUDA operation the guest observes is ordered before OP_SYNC, and cudaMalloc's
        // OP_ALLOC is processed in the same batch; the guest wakes PG_CMD_HEAD (futex) on SYNC and on ring-full
        // backpressure. Blocking indefinitely here removes the 20 Hz idle wakeups the 50 ms timeout caused.
        Atomics.wait(ctrl, PG_CMD_HEAD, head | 0);
        continue;
      }

      while (tail !== head) {
        const slot = (tail & (ringCap - 1)) * PG_ENTRY_WORDS;
        const op = ringU32[slot + 0];
        const a0 = ringU32[slot + 1];
        const a1 = ringU32[slot + 2];
        const a2 = ringU32[slot + 3];
        const a3 = ringU32[slot + 4];
        const a4 = ringU32[slot + 5];
        const a5 = ringU32[slot + 6];
        const a6 = ringU32[slot + 7];

        if (op === OP_ALLOC) {
          devBase = a0 >>> 0;
          if (a1 > devSize) {
            flushEnc();
            devSize = a1 >>> 0;
            devBuf.destroy();
            devBuf = device.createBuffer({
              label: 'physx_dev',
              size: devSize,
              usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
            });
            bindGroup = device.createBindGroup({
              layout: bindGroupLayout,
              entries: [
                { binding: 0, resource: { buffer: paramBuf, offset: 0, size: 400 } },
                { binding: 1, resource: { buffer: devBuf, offset: 0, size: devSize } },
              ],
            });
          }
          postLog(`physx-gpu: OP_ALLOC base=0x${devBase.toString(16)} size=${devSize >> 20} MiB`);
        } else if (op === OP_MEMSET) {
          const off = (a0 - devBase) >>> 0;
          const val = a1 & 0xff;
          const sz = a2 >>> 0;
          if (sz > 0 && off + sz <= devSize) {
            recordRange(off, sz);
            endPass();
            if (val === 0 && (off & 3) === 0 && (sz & 3) === 0) {
              ensureEnc();
              encoder.clearBuffer(devBuf, off, sz);
              encHasWork = true;
            } else {
              const aligned = (sz + 3) & ~3;
              if (uploadUsed + aligned > uploadCap) {
                flushEnc();
                ensureUpload(aligned);
              }
              uploadCpu.fill(val, uploadUsed, uploadUsed + sz);
              if (aligned > sz) uploadCpu.fill(0, uploadUsed + sz, uploadUsed + aligned);
              ensureEnc();
              encoder.copyBufferToBuffer(uploadBuf, uploadUsed, devBuf, off & ~3, aligned);
              uploadUsed += aligned;
              encHasWork = true;
            }
          }
        } else if (op === OP_H2D) {
          const devOff = (a0 - devBase) >>> 0;
          const guestVa = a1 >>> 0;
          const sz = a2 >>> 0;
          if (sz > 0 && devOff + sz <= devSize && guestVa + sz <= sabU8.byteLength) {
            recordRange(devOff, sz);
            if (profEnabled) profileH2D(devOff, guestVa, sz);
            // Stage H2D bytes into uploadCpu and copy inside the single step command encoder
            // to preserve strict CUDA stream order without per-H2D queue.submit() flushes.
            const aligned = (sz + 3) & ~3;
            if (uploadUsed + aligned > uploadCap) {
              flushEnc();
              ensureUpload(aligned);
            }
            const tStg = profEnabled ? performance.now() : 0;
            uploadCpu.set(sabU8.subarray(guestVa, guestVa + sz), uploadUsed);
            if (aligned > sz) uploadCpu.fill(0, uploadUsed + sz, uploadUsed + aligned);
            if (profEnabled) batchH2DStageMs += performance.now() - tStg;
            endPass();
            ensureEnc();
            encoder.copyBufferToBuffer(uploadBuf, uploadUsed, devBuf, devOff, aligned);
            uploadUsed += aligned;
            encHasWork = true;
            batchH2D += sz;
            totalH2DBytes += sz;
          }
        } else if (op === OP_D2D) {
          const dstOff = (a0 - devBase) >>> 0;
          const srcOff = (a1 - devBase) >>> 0;
          const sz = a2 >>> 0;
          if (sz > 0 && dstOff + sz <= devSize && srcOff + sz <= devSize) {
            recordRange(dstOff, sz);
            recordRange(srcOff, sz);
            endPass();
            ensureEnc();
            encoder.copyBufferToBuffer(devBuf, srcOff, devBuf, dstOff, (sz + 3) & ~3);
            encHasWork = true;
          }
        } else if (op === OP_LAUNCH) {
          const kid = a0;
          const gx = a1 || 1, gy = a2 || 1, bx = a3 || 1, by = a4 || 1, shm = a5 >>> 0;
          const argB = a6 >>> 0;
          const k = pipelines.get(kid);
          const capturing = dumpEnabled && (dumpStep > 0 ? activeSteps === dumpStep : activeSteps < 2);
          for (let i = 0; i < 16; i++) argWords[i] = ringU32[slot + 8 + i];

          let dumpRanges = null;
          let beforeSnap = null;
          if (capturing) {
            flushEnc();
            // Collect all ranges touched so far + any device pointers in the param blob (e.g. output buffers).
            const extra = touchedRanges.slice();
            const nW = Math.min(16, (argB + 3) >>> 2);
            for (let i = 0; i < nW; i++) {
              const w = argWords[i] >>> 0;
              if (w >= devBase && w < devBase + devSize) {
                const off = w - devBase;
                // If followed by a small count in {ptr, count} array descriptor, bound by count*160 (max 256 KiB), else 4 KiB
                const nextW = (i + 1 < nW) ? (argWords[i + 1] >>> 0) : 0;
                const est = (nextW > 0 && nextW <= 65536) ? Math.min(262144, nextW * 160) : 4096;
                extra.push([off & ~3, Math.min(devSize, (off + est + 3) & ~3)]);
              }
            }
            dumpRanges = mergeRanges(extra);
            beforeSnap = await readDevRanges(dumpRanges);
          }

          if (k) {
            if (paramSlot >= MAX_DISPATCHES_PER_BATCH) flushEnc();
            const baseW = paramSlot * PARAM_SLOT_WORDS;
            paramCpu.fill(0, baseW, baseW + 100);
            // c0[0x00] = shared window (0xff000000), c0[0x04] = local window (0xfe000000)
            paramCpu[baseW + 0] = 0xff000000 >>> 0;
            paramCpu[baseW + 1] = 0xfe000000 >>> 0;
            // c0[0x08] = blockDim.x | (blockDim.y << 16)
            paramCpu[baseW + 2] = (bx & 0xffff) | ((by & 0xffff) << 16);
            // c0[0x0c] = blockDim.z | (gridDim.x << 16)
            paramCpu[baseW + 3] = 1 | ((gx & 0xffff) << 16);
            // c0[0x20..0x5f] = packed kernel args
            const nArgW = Math.min(16, (argB + 3) >>> 2);
            for (let i = 0; i < nArgW; i++) paramCpu[baseW + 8 + i] = argWords[i];
            // word 64 = c14_0, word 65 = dev_base
            paramCpu[baseW + 64] = 0;
            paramCpu[baseW + 65] = devBase >>> 0;

            // Coalesce back-to-back dispatches into one active compute pass; WebGPU inserts
            // implicit storage-buffer barriers between dispatchWorkgroups within the pass.
            const noopCtrl = profEnabled && !hasTimestamp && activeSteps >= 500 && activeSteps < 550;
            ensurePass();
            activePass.setPipeline(k.pipe);
            activePass.setBindGroup(0, bindGroup, [paramSlot * PARAM_SLOT_BYTES]);
            activePass.dispatchWorkgroups(noopCtrl ? 0 : gx, gy, 1);
            encHasWork = true;
            paramSlot++;
            batchDispatches++;
            totalDispatches++;
            if (profEnabled) batchKernels[k.name] = (batchKernels[k.name] || 0) + 1;
            if (!firstDispatchLogged) {
              firstDispatchLogged = true;
              postLog(`physx-gpu: FIRST GPU DISPATCH #${kid} ${k.name} grid=(${gx},${gy}) blk=(${bx},${by}) argB=${argB} args=0x${(argWords[0]>>>0).toString(16)},0x${(argWords[1]>>>0).toString(16)},0x${(argWords[2]>>>0).toString(16)}`);
            }
          }

          if (capturing) {
            flushEnc();
            const afterSnap = await readDevRanges(dumpRanges);
            let totalChanged = 0;
            let totalBytes = 0;
            const rangeRecords = [];
            for (let i = 0; i < beforeSnap.length; i++) {
              const b = beforeSnap[i], a = afterSnap[i];
              let chg = 0;
              for (let j = 0; j < b.data.length; j++) if (b.data[j] !== a.data[j]) chg++;
              totalChanged += chg;
              totalBytes += b.len;
              rangeRecords.push({
                devVa: (devBase + b.off) >>> 0,
                offset: b.off,
                size: b.len,
                changedBytes: chg,
                beforeB64: u8ToB64(b.data),
                afterB64: u8ToB64(a.data),
              });
            }
            const paramsHex = wordsToHex(argWords, Math.min(64, argB));
            self.postMessage({
              type: 'dump',
              record: {
                step: activeSteps,
                launchIdx: totalDispatches,
                kernelId: kid,
                kernelName: k ? k.name : `unknown_${kid}`,
                grid: [gx, gy, 1],
                block: [bx, by, 1],
                shm,
                argBytes: argB,
                paramsHex,
                devBase,
                ranges: rangeRecords,
              },
            });
            postLog(`physx-gpu-dump: step=${activeSteps} launch=#${totalDispatches} ${k ? k.name : '?'} grid=(${gx},${gy}) blk=(${bx},${by}) argB=${argB} params=${paramsHex} ranges=${rangeRecords.length}(${totalBytes}B) changed=${totalChanged}B`);
          }
        } else if (op === OP_D2H) {
          const guestVa = a0 >>> 0;
          const devOff = (a1 - devBase) >>> 0;
          const sz = a2 >>> 0;
          if (sz > 0 && devOff + sz <= devSize && guestVa + sz <= sabU8.byteLength) {
            recordRange(devOff, sz);
            const copySz = (sz + 3) & ~3;
            const stgOff = stgUsed;
            ensureStaging(stgOff + copySz + TS_MAX_PASSES * 16 + 64);
            endPass();
            ensureEnc();
            encoder.copyBufferToBuffer(devBuf, devOff, stagingBuf, stgOff, copySz);
            encHasWork = true;
            pendingD2H.push({ guestVa, stgOff, sz, devOff });
            stgUsed += copySz;
            batchD2H += sz;
            totalD2HBytes += sz;
            totalD2HCopies++;
          }
        } else if (op === OP_SYNC) {
          const syncSeq = a0 >>> 0;
          const tSync0 = performance.now();
          endPass();

          let writeBufMs = 0;
          if (uploadUsed > 0) {
            const tw = performance.now();
            device.queue.writeBuffer(uploadBuf, 0, uploadCpu, 0, uploadUsed);
            writeBufMs += performance.now() - tw;
            uploadUsed = 0;
          }
          if (paramSlot > 0) {
            const tw = performance.now();
            device.queue.writeBuffer(paramBuf, 0, paramCpu, 0, paramSlot * PARAM_SLOT_WORDS);
            writeBufMs += performance.now() - tw;
            paramSlot = 0;
          }
          const h2dWriteMs = batchH2DStageMs + writeBufMs;

          let tsStgOff = -1;
          const tsPasses = (hasTimestamp && tsPassCount > 0 && encoder && encHasWork) ? tsPassCount : 0;
          if (tsPasses > 0) {
            const tsBytes = tsPasses * 16;
            tsStgOff = (stgUsed + 7) & ~7;
            ensureStaging(tsStgOff + tsBytes);
            encoder.resolveQuerySet(tsQuerySet, 0, tsPasses * 2, tsResolveBuf, 0);
            encoder.copyBufferToBuffer(tsResolveBuf, 0, stagingBuf, tsStgOff, tsBytes);
            stgUsed = tsStgOff + tsBytes;
          }

          const hadWork = Boolean(encoder && encHasWork);
          const tSub0 = performance.now();
          if (hadWork) {
            device.queue.submit([encoder.finish()]);
          }
          encoder = null;
          encHasWork = false;
          tsPassCount = 0;

          let submitWorkMs = 0;
          let mapResolveMs = 0;
          let d2hCopyMs = 0;
          let gpuExecMs = -1;

          if (stgUsed > 0) {
            if (profEnabled) {
              const workP = device.queue.onSubmittedWorkDone().then(() => performance.now() - tSub0);
              const mapP = stagingBuf.mapAsync(GPUMapMode.READ, 0, stgUsed).then(() => performance.now() - tSub0);
              [submitWorkMs, mapResolveMs] = await Promise.all([workP, mapP]);
            } else {
              await Promise.race([stagingBuf.mapAsync(GPUMapMode.READ, 0, stgUsed), lostP]);
            }
            const mapped = new Uint8Array(stagingBuf.getMappedRange(0, stgUsed));
            const tCpy0 = profEnabled ? performance.now() : 0;
            for (const cpy of pendingD2H) {
              sabU8.set(mapped.subarray(cpy.stgOff, cpy.stgOff + cpy.sz), cpy.guestVa);
            }
            if (profEnabled) d2hCopyMs = performance.now() - tCpy0;
            if (tsPasses > 0 && tsStgOff >= 0) {
              const tsBig = new BigUint64Array(mapped.buffer, mapped.byteOffset + tsStgOff, tsPasses * 2);
              let ns = 0n;
              for (let i = 0; i < tsPasses; i++) {
                const a = tsBig[i * 2], b = tsBig[i * 2 + 1];
                if (b >= a) ns += (b - a);
              }
              gpuExecMs = Number(ns) * 1e-6;
            }
            if (!firstD2HLogged && pendingD2H.length > 0) {
              firstD2HLogged = true;
              const c0 = pendingD2H[0];
              const w0 = c0.sz >= 4 ? new DataView(mapped.buffer, mapped.byteOffset + c0.stgOff, 4).getUint32(0, true) : 0;
              postLog(`physx-gpu: FIRST GPU D2H COPY sync=#${syncSeq} copies=${pendingD2H.length} bytes=${batchD2H} dst=0x${c0.guestVa.toString(16)} devOff=0x${c0.devOff.toString(16)} firstWord=0x${w0.toString(16)} gpuExecMs=${gpuExecMs >= 0 ? gpuExecMs.toFixed(3) : 'n/a'}`);
            }
            stagingBuf.unmap();
            pendingD2H = [];
            stgUsed = 0;
          } else if (hadWork) {
            submitWorkMs = await Promise.race([device.queue.onSubmittedWorkDone().then(() => performance.now() - tSub0), lostP]);
          }

          if (batchDispatches > 0) {
            activeSteps++;
            const dumpDoneAt = dumpStep > 0 ? (dumpStep + 1) : 2;
            if (dumpEnabled && !dumpSent && activeSteps >= dumpDoneAt) {
              dumpSent = true;
              self.postMessage({ type: 'dump_complete', devBase, devSize });
            }
          }

          totalSyncs++;
          const dtMs = profEnabled ? (performance.now() - tSync0) : 0;
          if (profEnabled && batchDispatches > 0) {
            const wasNoopCtrl = !hasTimestamp && activeSteps > 500 && activeSteps <= 550;
            if (wasNoopCtrl) {
              allNoopCtrlDt.push(dtMs);
            } else {
              allSyncDt.push(dtMs);
              allH2DWriteMs.push(h2dWriteMs);
              allSubmitWorkMs.push(submitWorkMs);
              allMapResolveMs.push(mapResolveMs);
              allD2HCopyMs.push(d2hCopyMs);
              if (gpuExecMs >= 0) allGpuExecMs.push(gpuExecMs);
            }
          }
          Atomics.store(ctrl, PG_CMD_TAIL, (tail + 1) | 0);
          Atomics.notify(ctrl, PG_CMD_TAIL, 1);      // release ring-full backpressure waiters in host/mafia.c
          Atomics.store(ctrl, PG_DISPATCHES, totalDispatches | 0);
          Atomics.store(ctrl, PG_D2H_COPIES, totalD2HCopies | 0);
          Atomics.store(ctrl, PG_D2H_BYTES, totalD2HBytes | 0);
          Atomics.store(ctrl, PG_H2D_BYTES, totalH2DBytes | 0);
          Atomics.store(ctrl, PG_SYNC_DONE, syncSeq | 0);
          Atomics.notify(ctrl, PG_SYNC_DONE, 1);

          if (profEnabled && ((batchDispatches > 0 && activeSteps <= 10) || (totalSyncs % 50) === 0)) {
            const kList = Object.entries(batchKernels).map(([n, c]) => `${n}:${c}`).join(',');
            let dtSummary = '';
            if (allSyncDt.length > 0 && (totalSyncs % 50) === 0) {
              dtSummary =
                ` dt_decomp(n=${allSyncDt.length}` +
                ` sync=${pct(allSyncDt,0.5).toFixed(2)}/${pct(allSyncDt,0.99).toFixed(2)}/${pct(allSyncDt,1).toFixed(2)}` +
                ` h2dW=${pct(allH2DWriteMs,0.5).toFixed(2)}/${pct(allH2DWriteMs,0.99).toFixed(2)}` +
                ` subDone=${pct(allSubmitWorkMs,0.5).toFixed(2)}/${pct(allSubmitWorkMs,0.99).toFixed(2)}` +
                ` mapRes=${pct(allMapResolveMs,0.5).toFixed(2)}/${pct(allMapResolveMs,0.99).toFixed(2)}` +
                ` d2hCpy=${pct(allD2HCopyMs,0.5).toFixed(2)}/${pct(allD2HCopyMs,0.99).toFixed(2)}` +
                (allGpuExecMs.length
                  ? ` gpuExec=${pct(allGpuExecMs,0.5).toFixed(2)}/${pct(allGpuExecMs,0.99).toFixed(2)}/${pct(allGpuExecMs,1).toFixed(2)}`
                  : ` noopCtrl=${allNoopCtrlDt.length ? pct(allNoopCtrlDt,0.5).toFixed(2) : 'n/a'}`) +
                ')';
            }
            postLog(`physx-gpu: sync #${syncSeq} activeStep=${activeSteps} dispatches=${batchDispatches} [${kList || 'none'}] h2d=${batchH2D}B d2h=${batchD2H}B dt=${dtMs.toFixed(2)}ms gpuExec=${gpuExecMs >= 0 ? gpuExecMs.toFixed(2) : 'n/a'}ms${dtSummary} (tot disp=${totalDispatches} d2h=${totalD2HCopies}/${totalD2HBytes}B)`);
          }
          if (profEnabled && (totalSyncs === 500 || totalSyncs === 1500 || totalSyncs === 2500 || totalSyncs === 3500 || totalSyncs === 3900)) {
            const top = Array.from(h2dRangeStats.values()).sort((a, b) => b.bytes - a.bytes).slice(0, 10);
            postLog(`physx-gpu-h2d-top: sync=#${syncSeq} uniqueRanges=${h2dRangeStats.size} totalH2DB=${totalH2DBytes}`);
            for (let i = 0; i < top.length; i++) {
              const r = top[i];
              const pctUnch = r.bytes > 0 ? (100 * r.unchangedBytes / r.bytes).toFixed(1) : '0.0';
              postLog(`physx-gpu-h2d-range #${i+1}: dev=0x${(devBase+r.devOff).toString(16)} guest=0x${r.guestVa.toString(16)} calls=${r.calls} bytes=${r.bytes} avg=${(r.bytes/r.calls).toFixed(0)}B range=${r.minSz}..${r.maxSz}B unchCalls=${r.unchangedCalls}/${r.calls} unchBytes=${r.unchangedBytes}B (${pctUnch}%)`);
            }
          }
          batchDispatches = 0;
          batchH2D = 0;
          batchD2H = 0;
          batchH2DStageMs = 0;
          batchKernels = {};
        }

        tail = (tail + 1) >>> 0;
        head = Atomics.load(ctrl, PG_CMD_HEAD) >>> 0;
      }
      Atomics.store(ctrl, PG_CMD_TAIL, tail | 0);
      Atomics.notify(ctrl, PG_CMD_TAIL, 1);           // wake a guest parked in physx_ring_push's ring-full wait
    }
  }

  self.onmessage = ({ data }) => {
    if (data?.type === 'init') {
      initGpu(data).catch(e => {
        if (ctrl) {
          Atomics.store(ctrl, PG_READY, 2);
          Atomics.notify(ctrl, PG_READY);
        }
        self.postMessage({ type: 'init_error', message: e?.message || String(e) });
      });
    }
  };
}
