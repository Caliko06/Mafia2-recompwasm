'use strict';
// Binaryen wasm-split lazy + background streaming secondary-module loader for Emscripten -pthread builds.
//
// Linked via `--pre-js web/split_loader.js` so BOTH the main thread and every pthread worker share the exact
// same placeholder proxy, table-patching logic, and MessageChannel + SharedArrayBuffer coordination.
//
// Design invariants:
//   1. Unsplit passthrough: if the primary WebAssembly.Module has zero `placeholder*` imports, this loader
//      instantiates it normally with zero extra fetches, workers, or proxies.
//   2. Fast cold boot: primary.wasm compiles via WebAssembly.compileStreaming and boots immediately.
//   3. Zero-duplicate-compile pthread sync:
//      - Main thread intercepts Emscripten's pthread CMD_LOAD and CMD_RUN postMessages and attaches a dedicated
//        MessagePort + SharedArrayBuffer control blocks (`ctrlSab`, `ctrl2Sab`) + per-shard growable byte SABs
//        (0 bytes committed unless a C-blocked worker needs them) + any already-compiled WebAssembly.Module.
//      - Main thread streams secondary.wasm in the background (`WebAssembly.compileStreaming`), instantiates it
//        asynchronously on main thread (`WebAssembly.instantiate` — avoids Chrome's 8 MiB main-thread sync limit!),
//        and posts the compiled WebAssembly.Module to every unpatched pthread worker over its MessagePort.
//      - Attaching compiled modules directly on CMD_RUN closes the separate-port race where CMD_RUN could overtake
//        MessagePort delivery and trap a worker inside C before its table was patched.
//      - Workers instantiate the received WebAssembly.Module synchronously (~2.5 ms, zero recompile) to patch
//        their thread-local WebAssembly.Table.
//   4. Transparent lazy fallback on early cold calls:
//      - If a pthread worker hits a cold `placeholder.<id>` slot while blocked inside C before its MessagePort
//        delivers the compiled module, it coordinates per shard via `ctrl2Sab` (Atomics.compareExchange +
//        Atomics.wait so concurrent workers never fire N simultaneous downloads), reads bytes from the shared
//        growable SAB when already published (~4 ms, zero sync XHR) or fetches once via sync XHR and publishes
//        into the growable SAB for any peer trapped workers, compiles, patches its own WebAssembly.Table, and
//        posts the compiled WebAssembly.Module back up to main thread so main + all idle/future workers reuse it.
//      - After patching, the placeholder delegates straight to `wasmTable.get(slot)(...args)`; every subsequent
//        call to any cold function goes directly through `call_indirect` with zero JS overhead.
(function initRnSplitLoader() {
  if (typeof globalThis === 'undefined') return;
  var isWorker = typeof WorkerGlobalScope !== 'undefined' && globalThis instanceof WorkerGlobalScope;

  // Shared control block layout (Int32Array over 32-byte SharedArrayBuffer):
  //   0: state  (0=IDLE, 1=FETCHING, 2=READY, 3=FAILED)
  //   1: mainInstantiated (0|1)
  //   2: workerInstantiations (count of workers that patched their table)
  //   3: placeholderHits (count of cold placeholder traps before table was patched)
  //   4: syncWorkerCompiles (count of workers that had to sync-compile while blocked in C)
  //   5: secondaryCompileMs (rounded ms)
  //   6: primaryCompileMs (rounded ms)
  //   7: primaryInstantiateMs (rounded ms)
  var STATE_IDLE = 0;
  var STATE_FETCHING = 1;
  var STATE_READY = 2;
  var STATE_FAILED = 3;

  var CMD_LOAD = 1; // Emscripten runtime_pthread.js CMD_LOAD
  var CMD_RUN = 2;  // Emscripten runtime_pthread.js CMD_RUN

  // Per-shard control block layout (Int32Array, SHARD_STRIDE=8 Int32 slots per shard, MAX_SHARDS=8):
  //   +0: state (0=IDLE, 1=FETCHING, 2=READY, 3=FAILED)
  //   +1: compileMs
  //   +2: bytesLen (0 = not published in bytesSabs[modId]; >0 = published byte length)
  //   +3: sabNeeded (count of C-blocked workers waiting for bytes in bytesSabs[modId])
  //   +4: sabHits (count of C-blocked workers that read secondary bytes from SAB)
  //   +5: xhrHits (count of C-blocked workers that fell back to sync XHR)
  //   +6: cmdRunInstantiations (count of workers patched synchronously on CMD_RUN before entering C)
  //   +7: sabPubLock (0=idle, 1=publishing, 2=published)
  var MAX_SHARDS = 8;
  var SHARD_STRIDE = 8;

  // Per-thread state (one module instance per thread/worker).
  var primaryMod = null;
  var primaryExports = null;
  var wasmTable = null;
  var importNamespace = 'primary';
  var secondaryUrls = Object.create(null); // modId -> resolved URL string
  var compiledModules = Object.create(null); // modId -> WebAssembly.Module
  var preloadedModules = Object.create(null); // modId -> Promise<{m: WebAssembly.Module, ms} | {e: Error}> started by the page
  var instantiated = Object.create(null); // modId -> boolean
  var inflightPromises = Object.create(null); // modId -> Promise<void>
  var ctrlSab = null;
  var ctrl = null;
  var ctrl2Sab = null;
  var ctrl2 = null;
  var bytesSabs = Object.create(null); // modId -> growable SharedArrayBuffer (0 bytes committed until grown)
  var splitActive = false;
  var placeholderModules = []; // list of module IDs (e.g. ['deferred'])
  var workerPorts = new Set(); // main thread only: MessagePort to each pthread worker
  var workerMeta = new Map(); // main thread only: port1 -> { acked: Set<modId>, running: boolean }
  var portToMain = null; // worker thread only: MessagePort back to main thread
  var onEventCb = null;
  var readyResolvers = [];
  var readyPromise = null;
  var primaryUrlResolved = '';
  var lastError = null;
  var preloadMode = 'after-primary'; // 'after-primary' | 'after-present' | 'lazy' | 'eager'
  var tableExportName = null; // which primary export holds the placeholder slots (split.json tableExport)

  function shardIndex(modId) {
    var i = placeholderModules.indexOf(modId);
    return i >= 0 && i < MAX_SHARDS ? i : -1;
  }

  function shardBase(modId) {
    var i = ctrl2 ? shardIndex(modId) : -1;
    return i >= 0 ? i * SHARD_STRIDE : -1;
  }

  function shardStateGet(modId) {
    var b = shardBase(modId);
    return b >= 0 ? Atomics.load(ctrl2, b) : -1;
  }

  function shardStateSet(modId, v) {
    var b = shardBase(modId);
    if (b >= 0) Atomics.store(ctrl2, b, v);
  }

  function shardStateNotify(modId) {
    var b = shardBase(modId);
    if (b >= 0) Atomics.notify(ctrl2, b);
  }

  function shardMsSet(modId, ms) {
    var b = shardBase(modId);
    if (b >= 0 && Atomics.load(ctrl2, b + 1) === 0) Atomics.store(ctrl2, b + 1, ms);
  }

  function shardBytesLen(modId) {
    var b = shardBase(modId);
    return b >= 0 ? Atomics.load(ctrl2, b + 2) : 0;
  }

  function shardSabNeeded(modId) {
    var b = shardBase(modId);
    return b >= 0 ? Atomics.load(ctrl2, b + 3) : 0;
  }

  function allShardsReady() {
    if (!ctrl2 || placeholderModules.length === 0) return false;
    for (var i = 0; i < placeholderModules.length; i++) {
      if (i >= MAX_SHARDS) return false;
      if (Atomics.load(ctrl2, i * SHARD_STRIDE) !== STATE_READY) return false;
    }
    return true;
  }

  function createGrowableBytesSab(maxBytes) {
    if (typeof SharedArrayBuffer !== 'function') return null;
    try {
      var sab = new SharedArrayBuffer(0, { maxByteLength: maxBytes });
      if (sab && typeof sab.grow === 'function') return sab;
    } catch (_) {}
    return null;
  }

  function publishBytesToSab(modId, arrayBuf) {
    var b = shardBase(modId);
    if (b < 0 || !arrayBuf) return false;
    var gsab = bytesSabs[modId];
    if (!gsab || typeof gsab.grow !== 'function') return false;
    var len = arrayBuf.byteLength >>> 0;
    if (len === 0) return false;
    if (typeof gsab.maxByteLength === 'number' && len > gsab.maxByteLength) return false;
    if (Atomics.load(ctrl2, b + 2) === len) return true;
    if (Atomics.compareExchange(ctrl2, b + 7, 0, 1) !== 0) {
      return Atomics.load(ctrl2, b + 2) === len;
    }
    try {
      if (gsab.byteLength < len) gsab.grow(len);
      new Uint8Array(gsab, 0, len).set(new Uint8Array(arrayBuf));
      Atomics.store(ctrl2, b + 2, len);
      Atomics.store(ctrl2, b + 7, 2);
      Atomics.notify(ctrl2, b + 2);
      return true;
    } catch (_) {
      Atomics.store(ctrl2, b + 7, 0);
      return false;
    }
  }

  function readBytesFromSab(modId) {
    var b = shardBase(modId);
    if (b < 0) return null;
    var gsab = bytesSabs[modId];
    if (!gsab) return null;
    var len = Atomics.load(ctrl2, b + 2);
    if (len <= 0 || gsab.byteLength < len) return null;
    var copy = new Uint8Array(len);
    copy.set(new Uint8Array(gsab, 0, len));
    return copy.buffer;
  }

  function hasRunningUnackedWorker(modId) {
    if (isWorker) return false;
    var found = false;
    workerMeta.forEach(function (meta) {
      if (meta.running && !meta.acked.has(modId)) found = true;
    });
    return found;
  }

  function emit(type, detail) {
    if (onEventCb) {
      try { onEventCb(type, detail || {}); } catch (_) {}
    }
  }

  function findTable(exportsObj, preferred) {
    if (!exportsObj) return null;
    if (preferred && exportsObj[preferred] instanceof WebAssembly.Table) return exportsObj[preferred];
    if (exportsObj.__indirect_function_table instanceof WebAssembly.Table) {
      return exportsObj.__indirect_function_table;
    }
    // A lifted Mafia module has two tables: Emscripten's 1-slot one and the guest dispatch table the lifter builds.
    // Only the dispatch table holds the placeholder slots, and it is the larger one. wasm-split records its export
    // name in split.json (tableExport); this is the fallback when the manifest is absent.
    var best = null;
    var keys = Object.keys(exportsObj);
    for (var i = 0; i < keys.length; i++) {
      var v = exportsObj[keys[i]];
      if (v instanceof WebAssembly.Table && (!best || v.length > best.length)) best = v;
    }
    return best;
  }

  function detectPlaceholderIds(mod) {
    var imps = WebAssembly.Module.imports(mod);
    var seen = Object.create(null);
    var ids = [];
    for (var i = 0; i < imps.length; i++) {
      var m = imps[i].module;
      if (m === 'placeholder') {
        if (!seen.deferred) { seen.deferred = true; ids.push('deferred'); }
      } else if (m.indexOf('placeholder.') === 0) {
        var id = m.slice('placeholder.'.length);
        if (!seen[id]) { seen[id] = true; ids.push(id); }
      }
    }
    return ids;
  }

  function resolveAbsUrl(u) {
    if (typeof location !== 'undefined' && location && location.href) {
      try { return new URL(u, location.href).href; } catch (_) {}
    }
    return u;
  }

  function resolveSecondaryUrl(modId) {
    if (secondaryUrls[modId]) {
      secondaryUrls[modId] = resolveAbsUrl(secondaryUrls[modId]);
      return secondaryUrls[modId];
    }
    var base = primaryUrlResolved || 'mafia2.wasm';
    var q = '';
    var qi = base.indexOf('?');
    if (qi >= 0) { q = base.slice(qi); base = base.slice(0, qi); }
    var url = resolveAbsUrl((base.endsWith('.wasm') ? base.slice(0, -5) : base) + '.' + modId + '.wasm' + q);
    secondaryUrls[modId] = url;
    return url;
  }

  function allInstantiated() {
    for (var i = 0; i < placeholderModules.length; i++) {
      if (!instantiated[placeholderModules[i]]) return false;
    }
    return placeholderModules.length > 0;
  }

  function resolveReadyWaiters(err) {
    var list = readyResolvers;
    readyResolvers = [];
    for (var i = 0; i < list.length; i++) {
      if (err) list[i].reject(err);
      else list[i].resolve(getStatus());
    }
  }

  function checkAllReady() {
    if (allInstantiated()) {
      if (ctrl && !isWorker) Atomics.store(ctrl, 1, 1);
      resolveReadyWaiters(null);
    }
  }

  function getStatus() {
    var st = ctrl ? Atomics.load(ctrl, 0) : STATE_IDLE;
    var stateNames = ['idle', 'loading', 'ready', 'failed'];
    var totalSabHits = 0;
    var totalXhrHits = 0;
    var totalCmdRunInsts = 0;
    var shards = placeholderModules.map(function (id) {
      var b = shardBase(id);
      var sabHits = b >= 0 ? Atomics.load(ctrl2, b + 4) : 0;
      var xhrHits = b >= 0 ? Atomics.load(ctrl2, b + 5) : 0;
      var cmdRunInsts = b >= 0 ? Atomics.load(ctrl2, b + 6) : 0;
      var sabBytes = b >= 0 ? Atomics.load(ctrl2, b + 2) : 0;
      totalSabHits += sabHits;
      totalXhrHits += xhrHits;
      totalCmdRunInsts += cmdRunInsts;
      return {
        id: id,
        state: b >= 0 ? stateNames[Atomics.load(ctrl2, b)] || 'unknown'
                      : (instantiated[id] ? 'ready' : 'idle'),
        compileMs: b >= 0 ? Atomics.load(ctrl2, b + 1) : 0,
        sabBytes: sabBytes,
        sabHits: sabHits,
        xhrHits: xhrHits,
        cmdRunInstantiations: cmdRunInsts,
        instantiated: Boolean(instantiated[id]),
      };
    });
    return {
      active: splitActive,
      isWorker: isWorker,
      state: stateNames[st] || 'unknown',
      preloadMode: preloadMode,
      modules: placeholderModules.slice(),
      shards: shards,
      instantiated: Object.assign({}, instantiated),
      mainInstantiated: ctrl ? Atomics.load(ctrl, 1) : (instantiated.deferred ? 1 : 0),
      workerInstantiations: ctrl ? Atomics.load(ctrl, 2) : 0,
      cmdRunInstantiations: totalCmdRunInsts,
      placeholderHits: ctrl ? Atomics.load(ctrl, 3) : 0,
      syncWorkerCompiles: ctrl ? Atomics.load(ctrl, 4) : 0,
      sabHits: totalSabHits,
      xhrHits: totalXhrHits,
      secondaryCompileMs: ctrl ? Atomics.load(ctrl, 5) : 0,
      primaryCompileMs: ctrl ? Atomics.load(ctrl, 6) : 0,
      primaryInstantiateMs: ctrl ? Atomics.load(ctrl, 7) : 0,
      error: lastError ? String(lastError) : null,
    };
  }

  function buildSecondaryImports() {
    var imp = Object.create(null);
    imp[importNamespace] = primaryExports;
    return imp;
  }

  // Synchronous secondary instantiation (always allowed on workers for any size; on main thread <= 8 MiB in Chrome).
  function instantiateSecondarySyncFromModule(modId, mod, fromCmdRun) {
    if (instantiated[modId]) return;
    if (!primaryExports) throw new Error('rnSplit: primary exports not ready for ' + modId);
    new WebAssembly.Instance(mod, buildSecondaryImports());
    instantiated[modId] = true;
    compiledModules[modId] = mod;
    if (ctrl) {
      if (isWorker) Atomics.add(ctrl, 2, 1);
      else Atomics.store(ctrl, 1, 1);
    }
    if (isWorker) {
      if (fromCmdRun) {
        var b = shardBase(modId);
        if (b >= 0) Atomics.add(ctrl2, b + 6, 1);
      }
      if (portToMain) {
        try { portToMain.postMessage({ type: 'instantiated', modId: modId }); } catch (_) {}
      }
    }
    emit('instantiated', { modId: modId, thread: isWorker ? 'worker' : 'main', sync: true });
    if (!isWorker) checkAllReady();
  }

  // Asynchronous secondary instantiation (safe on Chrome main thread for ANY size, including 653 MiB!).
  async function instantiateSecondaryAsyncFromModule(modId, mod) {
    if (instantiated[modId]) return;
    if (!primaryExports) throw new Error('rnSplit: primary exports not ready for ' + modId);
    await WebAssembly.instantiate(mod, buildSecondaryImports());
    instantiated[modId] = true;
    compiledModules[modId] = mod;
    if (ctrl) {
      if (isWorker) Atomics.add(ctrl, 2, 1);
      else Atomics.store(ctrl, 1, 1);
    }
    emit('instantiated', { modId: modId, thread: isWorker ? 'worker' : 'main', sync: false });
    if (!isWorker) checkAllReady();
  }

  function broadcastToWorkers(modId, mod, excludePort) {
    if (isWorker) return;
    workerPorts.forEach(function (port) {
      if (excludePort && port === excludePort) return;
      var meta = workerMeta.get(port);
      if (meta && meta.acked.has(modId)) return;
      try {
        port.postMessage({ type: 'secondary', modId: modId, module: mod });
      } catch (_) {}
    });
  }

  function fetchSecondaryBytesSync(url) {
    var xhr = new XMLHttpRequest();
    xhr.open('GET', url, false);
    if (isWorker) {
      xhr.responseType = 'arraybuffer';
      xhr.send(null);
      if (xhr.status !== 200 && xhr.status !== 0) {
        throw new Error('rnSplit: sync XHR failed for ' + url + ' (HTTP ' + xhr.status + ')');
      }
      if (!xhr.response || !(xhr.response instanceof ArrayBuffer) || xhr.response.byteLength === 0) {
        throw new Error('rnSplit: empty secondary wasm response for ' + url);
      }
      return xhr.response;
    }
    // Main browser document forbids responseType='arraybuffer' on sync XHR; use x-user-defined binary string.
    if (xhr.overrideMimeType) xhr.overrideMimeType('text/plain; charset=x-user-defined');
    xhr.send(null);
    if (xhr.status !== 200 && xhr.status !== 0) {
      throw new Error('rnSplit: sync XHR failed for ' + url + ' (HTTP ' + xhr.status + ')');
    }
    var txt = xhr.responseText;
    if (!txt || txt.length === 0) {
      throw new Error('rnSplit: empty secondary wasm response for ' + url);
    }
    var out = new Uint8Array(txt.length);
    for (var i = 0; i < txt.length; i++) out[i] = txt.charCodeAt(i) & 0xff;
    return out.buffer;
  }

  // Called synchronously from a placeholder stub when WASM invokes a cold function before table is patched.
  function ensureSecondarySync(modId, slot) {
    if (instantiated[modId]) return;
    if (ctrl) Atomics.add(ctrl, 3, 1);
    emit('placeholder-hit', { modId: modId, slot: slot, thread: isWorker ? 'worker' : 'main' });
    // workers have no onEvent: report the hit to the main thread so cold calls are attributable
    if (isWorker && portToMain) {
      try { portToMain.postMessage({ type: 'placeholder_hit', modId: modId, slot: String(slot) }); } catch (_) {}
    }

    // Fast path: compiled WebAssembly.Module already arrived via MessagePort, CMD_LOAD, or CMD_RUN!
    if (compiledModules[modId]) {
      instantiateSecondarySyncFromModule(modId, compiledModules[modId], false);
      return;
    }

    var url = resolveSecondaryUrl(modId);

    if (isWorker) {
      // Coordinate per shard across concurrent pthread workers so we do not storm the server with N downloads.
      var b = shardBase(modId);
      var stateArr = b >= 0 ? ctrl2 : ctrl;
      var stateIdx = b >= 0 ? b : 0;
      var iWon = false;
      if (stateArr) {
        var prev = Atomics.compareExchange(stateArr, stateIdx, STATE_IDLE, STATE_FETCHING);
        if (prev === STATE_IDLE) {
          iWon = true;
          if (ctrl) Atomics.compareExchange(ctrl, 0, STATE_IDLE, STATE_FETCHING);
          if (portToMain) {
            try { portToMain.postMessage({ type: 'need_secondary', modId: modId }); } catch (_) {}
          }
        } else if (prev === STATE_FETCHING) {
          // Signal the fetcher (main preload or peer winning worker) to publish bytes into bytesSabs[modId].
          if (b >= 0) Atomics.add(ctrl2, b + 3, 1);
          Atomics.wait(stateArr, stateIdx, STATE_FETCHING, 120000);
          var after = Atomics.load(stateArr, stateIdx);
          if (after === STATE_FAILED) {
            throw new Error('rnSplit: secondary module ' + modId + ' failed to load on peer thread');
          }
        } else if (prev === STATE_FAILED) {
          throw new Error('rnSplit: secondary module ' + modId + ' previously failed to load');
        }
      }

      // Re-check in case compiled module is already cached on this worker.
      if (compiledModules[modId]) {
        instantiateSecondarySyncFromModule(modId, compiledModules[modId], false);
        return;
      }

      // Blocked inside synchronous C call stack, so event loop cannot run port.onmessage.
      // Prefer shared-memory bytes (~4 ms copy, zero HTTP) published by the winner/main; fall back to sync XHR.
      try {
        var t0 = performance.now();
        var bytes = readBytesFromSab(modId);
        if (bytes) {
          if (b >= 0) Atomics.add(ctrl2, b + 4, 1);
        } else {
          bytes = fetchSecondaryBytesSync(url);
          if (b >= 0) Atomics.add(ctrl2, b + 5, 1);
          // Share fetched bytes into growable SAB so no subsequent trapped C worker ever pays sync XHR.
          publishBytesToSab(modId, bytes);
        }
        var mod = new WebAssembly.Module(bytes);
        var dt = Math.round(performance.now() - t0);
        if (ctrl) {
          Atomics.add(ctrl, 4, 1);
          if (Atomics.load(ctrl, 5) === 0) Atomics.store(ctrl, 5, dt);
        }
        shardMsSet(modId, dt);
        instantiateSecondarySyncFromModule(modId, mod, false);
        if (iWon && portToMain) {
          // Share this compiled WebAssembly.Module with main thread + all idle/future workers!
          try { portToMain.postMessage({ type: 'compiled', modId: modId, module: mod }); } catch (_) {}
        }
        if (iWon) {
          if (b >= 0) {
            Atomics.store(ctrl2, b, STATE_READY);
            Atomics.notify(ctrl2, b);
          }
          if (ctrl && (placeholderModules.length <= 1 || allShardsReady())) {
            Atomics.store(ctrl, 0, STATE_READY);
            Atomics.notify(ctrl, 0);
          }
        }
      } catch (err) {
        lastError = err;
        if (iWon) {
          if (b >= 0) {
            Atomics.store(ctrl2, b, STATE_FAILED);
            Atomics.notify(ctrl2, b);
          }
          if (ctrl) {
            Atomics.store(ctrl, 0, STATE_FAILED);
            Atomics.notify(ctrl, 0);
          }
        }
        throw err;
      }
      return;
    }

    // Main thread synchronous fallback (works for <= 8 MiB in Chrome, any size in WebKit).
    if (ctrl) Atomics.compareExchange(ctrl, 0, STATE_IDLE, STATE_FETCHING);
    var mb = shardBase(modId);
    if (mb >= 0) Atomics.compareExchange(ctrl2, mb, STATE_IDLE, STATE_FETCHING);
    try {
      var mt0 = performance.now();
      var mbytes = readBytesFromSab(modId) || fetchSecondaryBytesSync(url);
      if (hasRunningUnackedWorker(modId) || shardSabNeeded(modId) > 0) {
        publishBytesToSab(modId, mbytes);
      }
      var mmod = new WebAssembly.Module(mbytes);
      var mdt = Math.round(performance.now() - mt0);
      if (ctrl && Atomics.load(ctrl, 5) === 0) Atomics.store(ctrl, 5, mdt);
      shardMsSet(modId, mdt);
      instantiateSecondarySyncFromModule(modId, mmod, false);
      broadcastToWorkers(modId, mmod);
      if (mb >= 0) {
        Atomics.store(ctrl2, mb, STATE_READY);
        Atomics.notify(ctrl2, mb);
      }
      if (ctrl && (placeholderModules.length <= 1 || allShardsReady())) {
        Atomics.store(ctrl, 0, STATE_READY);
        Atomics.notify(ctrl, 0);
      }
    } catch (err) {
      lastError = err;
      if (mb >= 0) {
        Atomics.store(ctrl2, mb, STATE_FAILED);
        Atomics.notify(ctrl2, mb);
      }
      if (ctrl) {
        Atomics.store(ctrl, 0, STATE_FAILED);
        Atomics.notify(ctrl, 0);
      }
      if (err && /RangeError|disallowed on the main thread/i.test(String(err))) {
        throw new Error(
          'rnSplit: cold function (slot ' + slot + ') called synchronously on main thread before async preload ' +
          'completed for >8 MiB secondary (' + url + '). Keep main-thread functions in --keep-funcs or run guest ' +
          'code on pthreads (-sPROXY_TO_PTHREAD=1). Original error: ' + err.message
        );
      }
      throw err;
    }
  }

  // Main thread asynchronous streaming preload (compileStreaming + async WebAssembly.instantiate + push to workers).
  function preloadModuleAsync(modId) {
    if (isWorker) return Promise.resolve();
    if (instantiated[modId]) return Promise.resolve();
    if (inflightPromises[modId]) return inflightPromises[modId];

    var url = resolveSecondaryUrl(modId);
    var b = shardBase(modId);
    if (ctrl) Atomics.compareExchange(ctrl, 0, STATE_IDLE, STATE_FETCHING);
    if (b >= 0) Atomics.compareExchange(ctrl2, b, STATE_IDLE, STATE_FETCHING);
    emit('loading', { modId: modId, url: url });

    var p = (async function () {
      try {
        var mod = compiledModules[modId];
        if (!mod) {
          var t0 = performance.now();
          var dt;
          var pre = preloadedModules[modId] ? await preloadedModules[modId] : null;
          if (pre) {
            if (pre.e) throw pre.e;
            mod = pre.m;
            if (!mod) throw new Error('rnSplit: precompiled module ' + modId + ' missing');
            dt = pre.ms || Math.round(performance.now() - t0);
          } else {
            var resp = await fetch(url);
            if (!resp.ok) throw new Error('HTTP ' + resp.status + ' fetching ' + url);
            // If any pthread is already running in C (e.g. ?split=after-present or late preload) or actively waiting,
            // read the ArrayBuffer once so we publish it into the growable SAB with 1 fetch total (zero sync XHR).
            // Otherwise use pure WebAssembly.compileStreaming with 0 bytes of SAB RAM committed!
            var wantSab = hasRunningUnackedWorker(modId) || shardSabNeeded(modId) > 0;
            if (!wantSab && typeof WebAssembly.compileStreaming === 'function') {
              try {
                mod = await WebAssembly.compileStreaming(resp);
              } catch (_) {
                var resp2 = await fetch(url);
                if (!resp2.ok) throw new Error('HTTP ' + resp2.status + ' fetching ' + url);
                var ab2 = await resp2.arrayBuffer();
                if (hasRunningUnackedWorker(modId) || shardSabNeeded(modId) > 0) {
                  publishBytesToSab(modId, ab2);
                }
                mod = await WebAssembly.compile(ab2);
              }
            } else {
              var ab = await resp.arrayBuffer();
              if (wantSab || hasRunningUnackedWorker(modId) || shardSabNeeded(modId) > 0) {
                publishBytesToSab(modId, ab);
              }
              mod = await WebAssembly.compile(ab);
            }
            dt = Math.round(performance.now() - t0);
          }
          compiledModules[modId] = mod;
          if (ctrl) Atomics.store(ctrl, 5, dt);
          shardMsSet(modId, dt);
          emit('compiled', { modId: modId, ms: dt, url: url });
        }
        await instantiateSecondaryAsyncFromModule(modId, mod);
        broadcastToWorkers(modId, mod);
        // If a C-blocked worker began waiting while compileStreaming was in flight, populate the SAB before waking it.
        if (shardSabNeeded(modId) > 0 && shardBytesLen(modId) === 0) {
          try {
            var rSab = await fetch(url);
            if (rSab.ok) publishBytesToSab(modId, await rSab.arrayBuffer());
          } catch (_) {}
        }
        if (b >= 0) {
          Atomics.store(ctrl2, b, STATE_READY);
          Atomics.notify(ctrl2, b);
        }
        if (ctrl && (placeholderModules.length <= 1 || allShardsReady())) {
          Atomics.store(ctrl, 0, STATE_READY);
          Atomics.notify(ctrl, 0);
        }
      } catch (err) {
        lastError = err;
        if (b >= 0) {
          Atomics.store(ctrl2, b, STATE_FAILED);
          Atomics.notify(ctrl2, b);
        }
        if (ctrl) {
          Atomics.store(ctrl, 0, STATE_FAILED);
          Atomics.notify(ctrl, 0);
        }
        emit('error', { modId: modId, error: String(err) });
        resolveReadyWaiters(err);
        throw err;
      } finally {
        delete inflightPromises[modId];
      }
    })();

    inflightPromises[modId] = p;
    return p;
  }

  function preloadAll() {
    if (!splitActive || isWorker) return Promise.resolve(getStatus());
    return Promise.all(placeholderModules.map(preloadModuleAsync)).then(getStatus);
  }

  function whenReady() {
    if (!splitActive) return Promise.resolve(getStatus());
    if (allInstantiated()) return Promise.resolve(getStatus());
    if (!readyPromise) {
      readyPromise = new Promise(function (resolve, reject) {
        readyResolvers.push({ resolve: resolve, reject: reject });
      });
    }
    return readyPromise;
  }

  function wrapImportsWithPlaceholders(baseImports) {
    var placeholderCache = Object.create(null);
    return new Proxy(baseImports, {
      get: function (target, prop, receiver) {
        if (typeof prop === 'string' && (prop === 'placeholder' || prop.indexOf('placeholder.') === 0)) {
          var modId = prop === 'placeholder' ? 'deferred' : prop.slice('placeholder.'.length);
          if (!placeholderCache[modId]) {
            placeholderCache[modId] = new Proxy(Object.create(null), {
              get: function (_t, slotName) {
                var slotIdx = Number(slotName);
                var stub = function () {
                  ensureSecondarySync(modId, arguments.length === 1 ? slotName + ':' + arguments[0] : slotName);
                  if (!wasmTable) {
                    throw new Error('rnSplit: missing __indirect_function_table after loading ' + modId);
                  }
                  var realFn = wasmTable.get(slotIdx);
                  if (typeof realFn !== 'function' || realFn === stub) {
                    throw new Error('rnSplit: table slot ' + slotName + ' was not patched by ' + modId);
                  }
                  return realFn.apply(null, arguments);
                };
                return stub;
              },
            });
          }
          return placeholderCache[modId];
        }
        return Reflect.get(target, prop, receiver);
      },
    });
  }

  // Main thread: hook globalThis.Worker ONCE via a WeakMap registry keyed by primary WebAssembly.Module
  // so multiple module instances on the same page each coordinate their own pthread workers cleanly.
  function installMainWorkerHook() {
    if (isWorker || typeof globalThis.Worker !== 'function') return;
    if (!globalThis.__rnSplitRegistry) globalThis.__rnSplitRegistry = new WeakMap();
    if (globalThis.Worker.__rnSplitWrapped) return;
    var BaseWorker = globalThis.Worker;
    class RnSplitWorker extends BaseWorker {
      constructor(url, opts) {
        super(url, opts);
        this.__rnSplitPort = null;
        this.__rnSplitCoord = null;
        this.__rnSplitMeta = null;
      }
      postMessage(msg, transfer) {
        var reg = globalThis.__rnSplitRegistry;
        if (msg && typeof msg === 'object') {
          if (msg.cmd === CMD_LOAD && msg.wasmModule instanceof WebAssembly.Module && reg) {
            var coord = reg.get(msg.wasmModule);
            if (coord) {
              var ch = new MessageChannel();
              var port1 = ch.port1;
              var port2 = ch.port2;
              var meta = { acked: new Set(), running: false };
              this.__rnSplitPort = port1;
              this.__rnSplitCoord = coord;
              this.__rnSplitMeta = meta;
              coord.attachWorkerPort(port1, meta);
              var patchedLoad = Object.assign({}, msg, {
                rnSplit: coord.makeWorkerInitPayload(port2),
              });
              var xfer = Array.isArray(transfer) ? transfer.concat([port2]) : [port2];
              return super.postMessage(patchedLoad, xfer);
            }
          } else if (msg.cmd === CMD_RUN && this.__rnSplitCoord) {
            if (this.__rnSplitMeta) this.__rnSplitMeta.running = true;
            var runMods = this.__rnSplitCoord.makeRunPatchPayload(this.__rnSplitMeta ? this.__rnSplitMeta.acked : null);
            if (runMods) {
              var patchedRun = Object.assign({}, msg, { rnSplitModules: runMods });
              return super.postMessage(patchedRun, transfer);
            }
          }
        }
        return super.postMessage(msg, transfer);
      }
      terminate() {
        if (this.__rnSplitPort) {
          if (this.__rnSplitCoord) this.__rnSplitCoord.detachWorkerPort(this.__rnSplitPort);
          try { this.__rnSplitPort.close(); } catch (_) {}
          this.__rnSplitPort = null;
          this.__rnSplitCoord = null;
          this.__rnSplitMeta = null;
        }
        return super.terminate();
      }
    }
    RnSplitWorker.__rnSplitWrapped = true;
    globalThis.Worker = RnSplitWorker;
  }

  function registerMainCoordinator(mod) {
    if (isWorker || !globalThis.__rnSplitRegistry) return;
    globalThis.__rnSplitRegistry.set(mod, {
      workerPorts: workerPorts,
      attachWorkerPort: function (port1, meta) {
        workerPorts.add(port1);
        workerMeta.set(port1, meta || { acked: new Set(), running: false });
        port1.onmessage = function (ev) {
          var d = ev.data;
          if (!d || typeof d !== 'object') return;
          if (d.type === 'instantiated' && d.modId) {
            var m = workerMeta.get(port1);
            if (m) m.acked.add(d.modId);
          } else if (d.type === 'compiled' && d.module instanceof WebAssembly.Module) {
            var id = d.modId || 'deferred';
            var cm = workerMeta.get(port1);
            if (cm) cm.acked.add(id);
            compiledModules[id] = d.module;
            // Instantiate asynchronously on main thread (safe for >8 MiB!) and share with every other worker.
            instantiateSecondaryAsyncFromModule(id, d.module).catch(function (err) {
              lastError = err;
              emit('error', { modId: id, error: String(err) });
            });
            broadcastToWorkers(id, d.module, port1);
          } else if (d.type === 'fault') {
            emit('fault', { stack: d.stack });
          } else if (d.type === 'placeholder_hit') {
            emit('placeholder-hit', { modId: d.modId, slot: d.slot, thread: 'worker' });
          } else if (d.type === 'need_secondary') {
            var needId = d.modId || 'deferred';
            if (!instantiated[needId] && !compiledModules[needId] && shardStateGet(needId) === STATE_READY) {
              preloadModuleAsync(needId).catch(function () {});
            }
          }
        };
      },
      detachWorkerPort: function (port1) {
        workerPorts.delete(port1);
        workerMeta.delete(port1);
      },
      makeWorkerInitPayload: function (port2) {
        var snapshot = Object.create(null);
        for (var i = 0; i < placeholderModules.length; i++) {
          var pid = placeholderModules[i];
          if (compiledModules[pid]) snapshot[pid] = compiledModules[pid];
        }
        return {
          active: true,
          importNamespace: importNamespace,
          tableExport: tableExportName,
          placeholderModules: placeholderModules.slice(),
          secondaryUrls: Object.assign(Object.create(null), secondaryUrls),
          compiledModules: snapshot,
          ctrlSab: ctrlSab,
          ctrl2Sab: ctrl2Sab,
          bytesSabs: bytesSabs,
          port: port2,
        };
      },
      makeRunPatchPayload: function (ackedSet) {
        var patch = null;
        for (var i = 0; i < placeholderModules.length; i++) {
          var pid = placeholderModules[i];
          if (compiledModules[pid] && (!ackedSet || !ackedSet.has(pid))) {
            if (!patch) patch = Object.create(null);
            patch[pid] = compiledModules[pid];
          }
        }
        return patch;
      },
    });
  }

  // Worker thread: capture rnSplit payload from CMD_LOAD and rnSplitModules from CMD_RUN
  // strictly BEFORE Emscripten's self.onmessage handles CMD_LOAD / CMD_RUN.
  if (isWorker) {
    // Page-side Worker 'error' drops e.error.stack (WASM function numbers/offsets). Send it first (maxpayne-re e1fb1c9).
    globalThis.addEventListener('error', function (e) {
      var st = e && e.error && e.error.stack;
      if (st && portToMain) try { portToMain.postMessage({ type: 'fault', stack: String(st).slice(0, 1200) }); } catch (_) {}
    });
    globalThis.addEventListener('message', function onWorkerSplitInit(e) {
      var d = e.data;
      if (!d || typeof d !== 'object') return;
      if (d.cmd === CMD_LOAD && d.rnSplit) {
        var cfg = d.rnSplit;
        splitActive = Boolean(cfg.active);
        importNamespace = cfg.importNamespace || 'primary';
        placeholderModules = Array.isArray(cfg.placeholderModules) ? cfg.placeholderModules.slice() : [];
        secondaryUrls = Object.assign(Object.create(null), cfg.secondaryUrls || {});
        compiledModules = Object.assign(Object.create(null), cfg.compiledModules || {});
        ctrlSab = cfg.ctrlSab || null;
        ctrl = ctrlSab ? new Int32Array(ctrlSab) : null;
        ctrl2Sab = cfg.ctrl2Sab || null;
        ctrl2 = ctrl2Sab ? new Int32Array(ctrl2Sab) : null;
        bytesSabs = Object.assign(Object.create(null), cfg.bytesSabs || {});
        tableExportName = cfg.tableExport || null;
        portToMain = cfg.port || null;
        if (portToMain) {
          portToMain.onmessage = function (ev) {
            var m = ev.data;
            if (!m || typeof m !== 'object') return;
            if (m.type === 'secondary' && m.module instanceof WebAssembly.Module) {
              var id = m.modId || 'deferred';
              compiledModules[id] = m.module;
              if (primaryExports && !instantiated[id]) {
                try {
                  instantiateSecondarySyncFromModule(id, m.module, false);
                } catch (err) {
                  lastError = err;
                }
              }
            }
          };
        }
      } else if (d.cmd === CMD_RUN && d.rnSplitModules) {
        var runMods = d.rnSplitModules;
        var keys = Object.keys(runMods);
        for (var i = 0; i < keys.length; i++) {
          var mid = keys[i];
          var mod = runMods[mid];
          if (mod instanceof WebAssembly.Module) {
            compiledModules[mid] = mod;
            if (primaryExports && !instantiated[mid]) {
              try {
                instantiateSecondarySyncFromModule(mid, mod, true);
              } catch (err) {
                lastError = err;
              }
            }
          }
        }
      }
    });
  } else {
    installMainWorkerHook();
  }

  // Hook into Emscripten's Module object (created before --pre-js runs inside MODULARIZE factory).
  if (typeof Module !== 'undefined' && !Module['instantiateWasm']) {
    Module['instantiateWasm'] = function rnSplitInstantiateWasm(imports, receiveInstance) {
      if (isWorker) {
        // Emscripten pthread worker path: wasmModule is already set by runtime_pthread.js before createWasm().
        var mod = typeof wasmModule !== 'undefined' ? wasmModule : null;
        if (!mod) {
          throw new Error('rnSplit: wasmModule missing in pthread worker');
        }
        primaryMod = mod;
        var ids = placeholderModules.length ? placeholderModules : detectPlaceholderIds(mod);
        var inst;
        if (ids.length > 0) {
          splitActive = true;
          placeholderModules = ids;
          inst = new WebAssembly.Instance(mod, wrapImportsWithPlaceholders(imports));
          primaryExports = inst.exports;
          wasmTable = findTable(primaryExports, tableExportName);
          // If compiled secondary module(s) already arrived in CMD_LOAD, patch table immediately (~2.5 ms, zero recompile).
          for (var i = 0; i < ids.length; i++) {
            var id = ids[i];
            if (compiledModules[id] && !instantiated[id]) {
              instantiateSecondarySyncFromModule(id, compiledModules[id], false);
            }
          }
        } else {
          inst = new WebAssembly.Instance(mod, imports);
          primaryExports = inst.exports;
          wasmTable = findTable(primaryExports, tableExportName);
        }
        // Synchronous callback so runtime_pthread.js `run()` sees wasmExports immediately!
        receiveInstance(inst, mod);
        return inst.exports;
      }

      // Main thread path: stream-compile primary.wasm, detect split placeholders, boot immediately!
      var cfg = Module['rnSplit'] || {};
      importNamespace = cfg.importNamespace || 'primary';
      preloadMode = cfg.preload || 'after-primary';
      onEventCb = typeof cfg.onEvent === 'function' ? cfg.onEvent : null;
      if (cfg.secondaryUrls && typeof cfg.secondaryUrls === 'object') {
        Object.assign(secondaryUrls, cfg.secondaryUrls);
      }
      if (cfg.secondaryUrl) {
        secondaryUrls.deferred = cfg.secondaryUrl;
      }
      if (cfg.preloadModules && typeof cfg.preloadModules === 'object') {
        Object.assign(preloadedModules, cfg.preloadModules);
      }
      tableExportName = cfg.tableExport || null;

      // Resolve primary wasm URL via Emscripten's findWasmBinary() (which runs after instantiateWasm in preamble.js).
      var defaultPrimary = (typeof wasmBinaryFile === 'string' && wasmBinaryFile)
        ? wasmBinaryFile
        : (typeof findWasmBinary === 'function' ? findWasmBinary() : 'mafia2.wasm');
      primaryUrlResolved = resolveAbsUrl(cfg.primaryUrl || defaultPrimary);

      (async function () {
        var tCompile0 = performance.now();
        var mod, preMs = 0;
        if (cfg.primaryModule) {
          var pre = await cfg.primaryModule;
          if (pre.e) throw pre.e;
          mod = pre.m;
          if (!mod) throw new Error('rnSplit: precompiled primary module missing');
          preMs = pre.ms || 0;
        }
        if (!mod) {
          var resp = await fetch(primaryUrlResolved);
          if (!resp.ok) throw new Error('HTTP ' + resp.status + ' fetching ' + primaryUrlResolved);
          if (typeof WebAssembly.compileStreaming === 'function') {
            try {
              mod = await WebAssembly.compileStreaming(resp);
            } catch (_) {
              var resp2 = await fetch(primaryUrlResolved);
              if (!resp2.ok) throw new Error('HTTP ' + resp2.status + ' fetching ' + primaryUrlResolved);
              mod = await WebAssembly.compile(await resp2.arrayBuffer());
            }
          } else {
            mod = await WebAssembly.compile(await resp.arrayBuffer());
          }
        }
        var compileMs = preMs || Math.round(performance.now() - tCompile0);
        primaryMod = mod;

        var ids = detectPlaceholderIds(mod);
        var tInst0 = performance.now();
        var inst;
        if (ids.length > 0) {
          splitActive = true;
          placeholderModules = ids;
          ctrlSab = typeof SharedArrayBuffer === 'function' ? new SharedArrayBuffer(32) : null;
          ctrl = ctrlSab ? new Int32Array(ctrlSab) : null;
          ctrl2Sab = typeof SharedArrayBuffer === 'function'
            ? new SharedArrayBuffer(4 * SHARD_STRIDE * MAX_SHARDS)
            : null;
          ctrl2 = ctrl2Sab ? new Int32Array(ctrl2Sab) : null;
          bytesSabs = Object.create(null);
          var maxSabBytes = ids.length === 1 ? 256 * 1024 * 1024 : 128 * 1024 * 1024;
          for (var j = 0; j < ids.length; j++) {
            var gsab = createGrowableBytesSab(maxSabBytes);
            if (gsab) bytesSabs[ids[j]] = gsab;
          }
          if (ctrl) Atomics.store(ctrl, 6, compileMs);
          for (var i = 0; i < ids.length; i++) resolveSecondaryUrl(ids[i]);
          registerMainCoordinator(mod);
          // Use async WebAssembly.instantiate on main thread so >8 MiB primaries work in Chrome!
          inst = await WebAssembly.instantiate(mod, wrapImportsWithPlaceholders(imports));
          primaryExports = inst.exports;
          wasmTable = findTable(primaryExports, tableExportName);
        } else {
          splitActive = false;
          inst = await WebAssembly.instantiate(mod, imports);
          primaryExports = inst.exports;
          wasmTable = findTable(primaryExports, tableExportName);
        }
        var instMs = Math.round(performance.now() - tInst0);
        if (ctrl) Atomics.store(ctrl, 7, instMs);

        emit('primary-ready', {
          split: splitActive,
          modules: placeholderModules.slice(),
          compileMs: compileMs,
          instantiateMs: instMs,
        });

        receiveInstance(inst, mod);

        if (splitActive && (preloadMode === 'after-primary' || preloadMode === 'eager')) {
          preloadAll().catch(function () {});
        }
      })().catch(function (err) {
        lastError = err;
        emit('error', { modId: 'primary', error: String(err) });
        if (typeof abort === 'function') abort(String(err));
        else if (typeof Module['onAbort'] === 'function') Module['onAbort'](String(err));
        else console.error('rnSplit primary load failed:', err);
      });

      return {};
    };

    // Expose control & telemetry API directly on the Emscripten Module instance.
    Module['rnSplitControl'] = {
      status: getStatus,
      preload: preloadAll,
      whenReady: whenReady,
      isSplit: function () { return splitActive; },
    };
  }
})();
