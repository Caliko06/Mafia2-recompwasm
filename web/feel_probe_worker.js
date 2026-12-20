'use strict';
// Dedicated SAB observer worker for ?feel=1 latency profiling.
// Polls shared memory (input ring, dinput8 seen counters, GpuBox) via MessageChannel (~0.05-0.15 ms resolution)
// without touching the main thread, gpu_worker, or any WASM thread.

let memObj = null, curBuf = null;
let u32 = null, i32 = null, f64 = null;
let rBase = 0, sBase = 0, bBase = 0, tBase = 0, tF64Base = 0;

function syncViews() {
  const b = memObj ? memObj.buffer : curBuf;
  if (b && b !== curBuf) {
    curBuf = b;
    u32 = new Uint32Array(b);
    i32 = new Int32Array(b);
    f64 = new Float64Array(b);
  }
}
let timeOffset = 0;
let armed = false, armEnd = 0;
const events = [];
const MAX_EVENTS = 60000;
const stats = {
  polls: 0,
  kbIntervals: [],
  mouseIntervals: [],
  presIntervals: [],
  waitDurs: [],
  lastKbT: 0,
  lastMouseT: 0,
  lastPresT: 0,
  waitStartT: 0,
  startTelem: null,
  endTelem: null,
};

let prev = null;
const ch = new MessageChannel();

const nowPage = () => performance.now() + timeOffset;

function snapTelem() {
  if (!tBase) return null;
  return {
    gpu_wait_ms: +f64[tF64Base + 0].toFixed(3),
    vsync_ms: +f64[tF64Base + 7].toFixed(3),
    presents: u32[tBase + 20] >>> 0,
    clock_calls: u32[tBase + 26] >>> 0,
  };
}

function sampleOnce(t) {
  syncViews();
  const head = Atomics.load(u32, rBase + 0);
  const tail = Atomics.load(u32, rBase + 1);
  const rdx = Atomics.load(i32, rBase + 2);
  const rdy = Atomics.load(i32, rBase + 3);
  const excl = Atomics.load(u32, rBase + 5);

  const kbR = Atomics.load(u32, sBase + 0);
  const mR = Atomics.load(u32, sBase + 1);
  const kbE = Atomics.load(u32, sBase + 2);
  const mE = Atomics.load(u32, sBase + 3);
  const sdx = Atomics.load(i32, sBase + 4);
  const sdy = Atomics.load(i32, sBase + 5);
  const b0 = Atomics.load(u32, sBase + 6);
  const b1 = Atomics.load(u32, sBase + 7);
  const kW = Atomics.load(u32, sBase + 14 + 0x11);

  const seq = Atomics.load(u32, bBase + 1);
  const pres = Atomics.load(u32, bBase + 2);
  const ww = Atomics.load(u32, bBase + 3);
  const done = Atomics.load(u32, bBase + 32);
  const shn = Atomics.load(u32, bBase + 33);

  stats.polls++;
  if (!prev) {
    prev = { head, tail, rdx, rdy, excl, kbR, mR, kbE, mE, sdx, sdy, b0, b1, kW, seq, pres, ww, done, shn };
    return;
  }

  let mask = 0;
  if (head !== prev.head) mask |= 1 << 0;
  if (tail !== prev.tail) mask |= 1 << 1;
  if (rdx !== prev.rdx || rdy !== prev.rdy) mask |= 1 << 2;
  if (excl !== prev.excl) mask |= 1 << 3;
  if (kbR !== prev.kbR) {
    mask |= 1 << 4;
    if (stats.lastKbT && stats.kbIntervals.length < 4000) stats.kbIntervals.push(+(t - stats.lastKbT).toFixed(3));
    stats.lastKbT = t;
  }
  if (mR !== prev.mR) {
    mask |= 1 << 5;
    if (stats.lastMouseT && stats.mouseIntervals.length < 4000) stats.mouseIntervals.push(+(t - stats.lastMouseT).toFixed(3));
    stats.lastMouseT = t;
  }
  if (kbE !== prev.kbE) mask |= 1 << 6;
  if (mE !== prev.mE) mask |= 1 << 7;
  if (sdx !== prev.sdx || sdy !== prev.sdy) mask |= 1 << 8;
  if (b0 !== prev.b0) mask |= 1 << 9;
  if (b1 !== prev.b1) mask |= 1 << 10;
  if (kW !== prev.kW) mask |= 1 << 11;
  if (seq !== prev.seq) mask |= 1 << 12;
  if (pres !== prev.pres) {
    mask |= 1 << 13;
    if (stats.lastPresT && stats.presIntervals.length < 4000) stats.presIntervals.push(+(t - stats.lastPresT).toFixed(3));
    stats.lastPresT = t;
  }
  if (ww !== prev.ww) {
    mask |= 1 << 14;
    if (ww > 0 && prev.ww === 0) stats.waitStartT = t;
    else if (ww === 0 && prev.ww > 0 && stats.waitStartT && stats.waitDurs.length < 4000) {
      stats.waitDurs.push(+(t - stats.waitStartT).toFixed(3));
      stats.waitStartT = 0;
    }
  }
  if (done !== prev.done) mask |= 1 << 15;
  if (shn !== prev.shn) mask |= 1 << 16;

  if (mask && events.length < MAX_EVENTS) {
    events.push([
      +t.toFixed(3), mask,
      head, tail, rdx, rdy, excl,
      kbR, mR, kbE, mE, sdx, sdy, b0, b1, kW,
      seq, pres, ww, done, shn,
    ]);
  }
  prev.head = head; prev.tail = tail; prev.rdx = rdx; prev.rdy = rdy; prev.excl = excl;
  prev.kbR = kbR; prev.mR = mR; prev.kbE = kbE; prev.mE = mE;
  prev.sdx = sdx; prev.sdy = sdy; prev.b0 = b0; prev.b1 = b1; prev.kW = kW;
  prev.seq = seq; prev.pres = pres; prev.ww = ww; prev.done = done; prev.shn = shn;
}

ch.port1.onmessage = () => {
  if (!armed) return;
  const t = nowPage();
  sampleOnce(t);
  if (t >= armEnd) {
    armed = false;
    stats.endTelem = snapTelem();
    return;
  }
  ch.port2.postMessage(0);
};

self.onmessage = ({ data }) => {
  if (!data) return;
  if (data.type === 'init') {
    memObj = data.memory || null;
    curBuf = memObj ? memObj.buffer : data.sab;
    u32 = new Uint32Array(curBuf);
    i32 = new Int32Array(curBuf);
    f64 = new Float64Array(curBuf);
    rBase = data.ringAddr >>> 2;
    sBase = data.seenAddr >>> 2;
    bBase = data.boxAddr >>> 2;
    tBase = data.telemAddr >>> 2;
    tF64Base = data.telemAddr >>> 3;
    timeOffset = data.pageTimeOrigin ? (performance.timeOrigin - data.pageTimeOrigin) : 0;
    self.postMessage({ type: 'ready', timeOffset });
    return;
  }
  if (data.type === 'arm') {
    const dur = data.durationMs || 25000;
    if (data.reset) {
      events.length = 0;
      stats.polls = 0;
      stats.kbIntervals.length = 0;
      stats.mouseIntervals.length = 0;
      stats.presIntervals.length = 0;
      stats.waitDurs.length = 0;
      stats.lastKbT = 0; stats.lastMouseT = 0; stats.lastPresT = 0; stats.waitStartT = 0;
      prev = null;
    }
    stats.startTelem = snapTelem();
    armEnd = nowPage() + dur;
    if (!armed) {
      armed = true;
      sampleOnce(nowPage());
      ch.port2.postMessage(0);
    }
    self.postMessage({ type: 'rpc_ok', id: data.id, value: true });
    return;
  }
  if (data.type === 'stop_and_dump') {
    armed = false;
    stats.endTelem = snapTelem();
    self.postMessage({
      type: 'rpc_ok',
      id: data.id,
      value: {
        timeOffset,
        stats,
        cols: ['t', 'mask', 'head', 'tail', 'rdx', 'rdy', 'excl', 'kbR', 'mR', 'kbE', 'mE', 'sdx', 'sdy', 'b0', 'b1', 'kW', 'seq', 'pres', 'ww', 'done', 'shn'],
        events: events.slice(),
      },
    });
  }
};
