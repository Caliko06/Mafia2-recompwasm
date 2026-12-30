// Browser audio: an AudioWorklet plays the PCM ring that host/dsound.c's mixer thread fills in the shared heap.
// Ring header (u32 words, host/dsound.c ring_hdr): [0] frames written (mixer), [1] frames taken (here),
// [2] ring address (bytes), [3] ring size in stereo float frames, [4] frames of silence played (underruns),
// [5] resyncs, [6] peak level (0..32767) since web/telemetry.js last cleared it, [7] samples the mixer saturated at full scale (written by host/dsound.c emit, never cleared), [8] frames a resync skipped (audio dropped here), [9] frames the mixer overwrote before this page took them (written by emit), [10] ring fill in frames at the last block (fill - target = drift), [11] largest |fill - target| since tools/air/web_boot.mjs last cleared it. The mixer keeps ~2048 frames (46 ms) ahead of the wall clock; the worklet keeps its own fill
// between LOW and HIGH frames and jumps to the target when it drifts out (audio clock vs wall clock).
'use strict';
const WORKLET = `
class RingPlayer extends AudioWorkletProcessor {
  constructor(o) {
    super();
    const { sab, hdr, ring, size, target = 1024, high, ratio, warp, perfAudio } = o.processorOptions;
    this.warp = warp ? new Uint32Array(sab, warp, 1) : null;   // bullet time (host/win32.c warp_cur): the mixer's clock runs at q16/65536
    this.ratio = ratio || 1; this.frac = 0;       // mixer frames per output frame (44100 / device rate)
    this.h = new Uint32Array(sab, hdr, 12);
    this.taken = new Int32Array(sab, hdr + 4, 1);
    this.r = new Float32Array(sab, ring, 2 * size);
    const baseTarget = perfAudio ? 2048 : target;
    this.size = size; this.target = baseTarget; this.high = high; this.synced = false; this.quiet = 0; this.ramp = 1;
    this.prefillFrames = 0; this.prefillCallbacks = perfAudio ? 30 : 0;
    this.lastL = 0; this.lastR = 0; this.errLP = 0; this.nudge = 0;
    // Adaptive target + burst cushion (ported from wasm-kit/win32/web/audio.js, moto e40 trace):
    // +512 per shortage it could have covered, -128 after 4 s clean; big-block devices keep \`extra\` frames waiting (0 on desktop).
    this.base = baseTarget; this.maxTarget = Math.max(baseTarget, high - 1024); this.clean = 0;
    this.run = 0; this.runT0 = 0; this.runAt = 0; this.block = 0; this.runs = 0; this.bigs = 0; this.sized = false; this.sinceBig = 1e9;
    this.maxExtra = Math.max(0, size - 1536 - baseTarget); this.extra = 0; this.hold = false; this.drift = 0;
    this.short = 0; this.shorts = 0; this.sinceShort = 0;
    this.top = 0; this.low = 1e9; this.dip = 1e9; this.seen = 0; this.dipSeen = 0; this.over = 0;
    this.port.onmessage = e => {
      if (e.data && e.data.type === 'resync') { this.synced = false; this.ramp = 0; this.frac = 0; this.errLP = 0; this.nudge = 0; this.hold = this.extra > 0; }
    };
  }
  measure(n) {
    const now = Date.now();
    this.sinceBig += n;
    if (now - this.runAt < 4 && now - this.runT0 < 2 + 500 * this.run / sampleRate) this.run += n;
    else {
      if (++this.runs > 2 && this.run > 4096) {
        this.bigs++; this.sinceBig = 0;
        if (this.run < 12288) this.block = this.run;
      }
      this.run = n; this.runT0 = now;
    }
    this.runAt = now;
    if (!this.sized && this.runs > 8) {
      this.sized = true;
      if (this.block && this.bigs > this.runs / 2 && !this.extra) this.cushion(this.block + 6144);
    }
  }
  cushion(frames) { this.extra = Math.min(this.maxExtra, frames); this.hold = true; this.top = 0; }
  shortage(n, fill) {
    this.sinceShort += n;
    if (!this.short || fill <= 128) return;
    if (this.short < 4096) this.target = Math.min(this.maxTarget, this.target + 512);
    if (this.synced && this.sinceBig < 4 * sampleRate) {
      if (this.short > 1024) {
        this.shorts = this.sinceShort < 4 * sampleRate ? this.shorts + 1 : 1; this.sinceShort = 0;
        if (this.shorts >= 2) this.cushion(this.extra + this.short + 512);
      } else if (this.extra) this.extra = Math.min(this.maxExtra, this.extra + this.short + 256);
    }
    this.short = 0;
  }
  fade(L, R, k) {
    this.lastL *= 0.85; this.lastR *= 0.85;
    if (Math.abs(this.lastL) < 1e-5) this.lastL = 0;
    if (Math.abs(this.lastR) < 1e-5) this.lastR = 0;
    if (R) { L[k] = this.lastL; R[k] = this.lastR; } else { L[k] = 0.5 * (this.lastL + this.lastR); }
  }
  process(_, outputs) {
    const out = outputs[0];
    if (!out || !out[0]) return true;
    const L = out[0], R = out[1] || null, n = L.length, h = this.h;
    this.measure(n);
    const w = Atomics.load(h, 0);
    let t = Atomics.load(h, 1);
    if (!w) { L.fill(0); if (R) R.fill(0); this.lastL = 0; this.lastR = 0; return true; }          // the game has not opened DirectSound yet
    let fill = (w - t) | 0;
    this.shortage(n, fill);
    if (this.extra && this.sinceBig > 10 * sampleRate) { this.extra = 0; this.hold = false; }
    const want = Math.min(this.target + this.extra, this.size - 1536);
    if (this.hold) {
      if (fill < want) { for (let k = 0; k < n; k++) this.fade(L, R, k); Atomics.add(h, 4, n); return true; }
      this.hold = false; this.ramp = 0;
    }
    if (this.prefillCallbacks > 0) {
      if (fill < want && this.prefillFrames < 0.08 * 44100 / this.ratio) {
        this.prefillCallbacks--;
        this.prefillFrames += n;
        L.fill(0); if (R) R.fill(0);
        return true;
      }
      this.prefillCallbacks = 0;
    }
    if (!this.synced || fill > (this.extra ? this.size - 256 : this.high) || fill < -this.size) {          // first block, or the clocks drifted apart
      if (this.synced) { Atomics.add(h, 5, 1); if (fill > want) Atomics.add(h, 8, fill - want); }
      t = w > want ? ((w - want) >>> 0) : 0; this.frac = 0; fill = (w - t) | 0; this.synced = true;
      this.ramp = 0; this.errLP = 0; this.nudge = 0;                                          // 3 ms fade: the jump is a step, not a click
    }
    let peak = 0, sil = 0;
    // Dynamic Rate Control (RetroArch/Dolphin technique): nudge resampling ratio by at most +-0.4% (<7 cents, inaudible)
    // with low-pass filtered error (tau ~145 ms) + slew limit (<=0.087 cents/block); big-block devices track block peaks up to +-4%.
    let pace = this.ratio;
    if (this.warp) { const q = Atomics.load(this.warp, 0); if (q && q !== 65536) pace *= q / 65536; }   // slower and lower, like the world
    if (this.extra) {
      this.top = Math.max(this.top, fill); this.low = Math.min(this.low, fill - n); this.dip = Math.min(this.dip, fill - n);
      if ((this.seen += n) >= sampleRate / 2) { this.drift += (this.top - want - this.drift) * 0.2; this.top = 0; this.seen = 0; }
      if ((this.dipSeen += n) >= 8 * sampleRate) { this.over = this.dip > 6144 ? this.dip - 3072 : 0; this.dip = 1e9; this.dipSeen = 0; }
      if (this.over) {
        const cut = Math.min(this.over, fill - n); this.over = 0;
        if (cut > 0) { t = (t + cut) >>> 0; fill -= cut; this.extra = Math.max(1, this.extra - cut); this.ramp = 0; Atomics.add(h, 5, 1); Atomics.add(h, 8, cut); }
      }
    }
    const err = fill - want;
    Atomics.store(h, 10, fill > 0 ? fill : 0);
    if (Math.abs(err) > Atomics.load(h, 11)) Atomics.store(h, 11, Math.abs(err));
    let effRatio = pace;
    if (this.extra) {
      this.errLP = 0; this.nudge = 0;
      effRatio = pace * (1 + Math.max(-0.04, Math.min(0.04, this.drift * 3e-6)));
    } else {
      this.errLP += (err - this.errLP) * 0.02;
      const goal = Math.abs(this.errLP) > 64 ? Math.max(-0.004, Math.min(0.004, this.errLP * 4e-6)) : 0;
      this.nudge += Math.max(-0.00005, Math.min(0.00005, goal - this.nudge));
      if (this.nudge !== 0) effRatio *= 1 + this.nudge;
    }
    const resamp = effRatio !== 1 || this.frac !== 0;
    for (let k = 0; k < n; k++, t = (t + 1) >>> 0) {
      let lv, rv;
      const rem = (w - t) | 0;
      if (resamp && rem > 1) {                   // device rate != 44100 or DRC active: linear interpolation between t and t+1
        const i = 2 * (t % this.size), j = 2 * (((t + 1) >>> 0) % this.size), f = this.frac;
        lv = this.r[i] + (this.r[j] - this.r[i]) * f; rv = this.r[i + 1] + (this.r[j + 1] - this.r[i + 1]) * f;
        const a = f + effRatio, s = Math.floor(a); this.frac = a - s; t = (t + s - 1) >>> 0;   // loop adds the last 1
      } else if (resamp && rem > 0) {                // boundary sample under 48 kHz / DRC: hold sample and keep fractional phase
        const i = 2 * (t % this.size); lv = this.r[i]; rv = this.r[i + 1];
        const a = this.frac + effRatio, s = Math.floor(a); this.frac = a - s; t = (t + s - 1) >>> 0;
      } else if (rem > 0) {
        const i = 2 * (t % this.size); lv = this.r[i]; rv = this.r[i + 1];
      } else {
        // Underrun (e.g. chapter load spike): smoothly decay tail to 0 instead of hard-stepping to eliminate clicks.
        this.fade(L, R, k);
        sil++; this.ramp = 0; this.frac = 0; t = (w - 1) >>> 0; continue;
      }
      if (this.ramp < 1) { this.ramp = Math.min(1, this.ramp + 1 / 128); lv *= this.ramp; rv *= this.ramp; }
      this.lastL = lv; this.lastR = rv;
      if (R) { L[k] = lv; R[k] = rv; } else { L[k] = 0.5 * (lv + rv); }
      const m = Math.max(Math.abs(lv), Math.abs(rv)) * 32767 | 0;
      if (m > peak) peak = m;
    }
    if (sil) {
      Atomics.add(h, 4, sil);
      this.clean = 0; this.short += sil;
    } else if ((this.target > this.base || this.extra) && (this.clean += n) >= 4 * sampleRate) {
      this.clean = 0; this.target = Math.max(this.base, this.target - 128);
      if (this.extra) { if (this.low > 2048) this.extra = Math.max(0, this.extra - 256); this.low = 1e9; }
    }
    Atomics.store(h, 1, t);
    Atomics.notify(this.taken, 0, 1);  // coarse-clock mixer, host/dsound.c
    if (peak > Atomics.load(h, 6)) Atomics.store(h, 6, peak);
    return true;
  }
}
registerProcessor('mafia-ring', RingPlayer);
`;

// No sound is never a stop: a browser without AudioWorklet, a refused worklet module or a context the browser will not make
// resolves null with one log line, and the game plays on mute (web/index.html).
async function startAudio(M, log, { perfAudio = false } = {}) {
  const say = log || (() => {});
  const hdr = M._rn_audio_ring() >>> 0;                          // byte address of the header
  const H = new Uint32Array(M.HEAPU8.buffer, hdr, 12);
  const Ctx = window.AudioContext || window.webkitAudioContext;
  if (!Ctx || typeof AudioWorkletNode === 'undefined') { say('audio off: no AudioWorklet in this browser'); return null; }
  // 44100 is a request: iOS Safari and Bluetooth outputs may keep 48000, the worklet resamples by ratio. A browser that
  // refuses the rate (NotSupportedError) gets the device's own.
  // iOS Safari 16.4+ defaults WebAudio to "ambient", so the hardware mute switch silences the entire game even while running.
  const setPlaybackSession = () => { try { if (navigator.audioSession && navigator.audioSession.type !== 'playback') navigator.audioSession.type = 'playback'; } catch {} };
  setPlaybackSession();
  let ctx;
  try { ctx = new Ctx({ sampleRate: 44100, latencyHint: 'interactive' }); }
  catch (e) { say(`audio context at 44100 Hz refused (${e.name}), using the device rate`); try { ctx = new Ctx({ latencyHint: 'interactive' }); } catch (e2) { say(`audio off: ${e2.name}: ${e2.message}`); return null; } }
  if (!ctx.audioWorklet) { say('audio off: no audioWorklet (not a secure context?)'); ctx.close().catch(() => {}); return null; }
  const blobUrl = URL.createObjectURL(new Blob([WORKLET], { type: 'text/javascript' }));
  // A page whose audio device is dead (headless Chrome with --mute-audio has been seen to do this) can leave
  // addModule pending for minutes while the context reports "error from the audio device". The boot never waits on
  // sound: past this bound the game runs silent and the ring simply stays empty.
  const loaded = (p, ms) => Promise.race([p, new Promise((_, no) => setTimeout(() => no(Object.assign(Error('worklet load timed out'), { name: 'TimeoutError' })), ms))]);
  let node;
  try {
    try { await loaded(ctx.audioWorklet.addModule(blobUrl), 6000); }
    catch (e) {
      say(`audio worklet blob: failed (${e.name}: ${e.message}), trying data:`);
      await loaded(ctx.audioWorklet.addModule('data:text/javascript,' + encodeURIComponent(WORKLET)), 6000);
    }
    node = new AudioWorkletNode(ctx, 'mafia-ring', {
      numberOfInputs: 0, outputChannelCount: [2],
      processorOptions: { sab: M.HEAPU8.buffer, hdr, ring: H[2], size: H[3], perfAudio, high: 6144, ratio: 44100 / ctx.sampleRate,
                          warp: M._rn_timewarp_addr ? (M._rn_timewarp_addr() >>> 0) : 0 },
    });
    node.onprocessorerror = e => say(`audio worklet processorerror: ${e?.message || e?.type || e}`);
    // host/dsound.c emit() saturates the ring at 1 / 0.67 (its OUT_GAIN), so this gain also is the mix's headroom.
    const out = ctx.createGain(); out.gain.value = 0.67;
    node.connect(out); out.connect(ctx.destination);
  } catch (e) { say(`audio off: worklet refused (${e.name}: ${e.message})`); ctx.close().catch(() => {}); return null; }
  finally { URL.revokeObjectURL(blobUrl); }
  say(`audio worklet up, context ${ctx.state} at ${ctx.sampleRate} Hz, ring ${H[3]} frames`);
  // Chrome starts a context suspended until a gesture; the first click or key on the page resumes it.
  // Safari session): a small banner says so and goes away when the context runs. It never blocks the boot (headless gates).
  let note = null;
  const banner = on => {
    if (on && !note && document.body) {
      note = document.createElement('div'); note.textContent = 'Click or press a key for sound';
      note.className = 'notice'; note.setAttribute('role', 'status');
      document.body.appendChild(note);
    } else if (!on && note) { note.remove(); note = null; }
  };
  let armed = false, prevState = ctx.state;
  const UNLOCK = ['pointerdown', 'mousedown', 'click', 'keydown'];
  const requestResync = () => { try { node.port.postMessage({ type: 'resync' }); } catch {} };
  const arm = on => {
    if (on === armed) return;
    armed = on;
    for (const ev of UNLOCK) (on ? addEventListener : removeEventListener)(ev, resume, true);
  };
  const onVis = () => {
    if (document.visibilityState === 'visible') {
      requestResync();
      resume();
    }
  };
  const onFocus = () => { if (ctx.state !== 'running') resume(); };
  const onInterrupt = () => { setPlaybackSession(); requestResync(); resume(); };
  document.addEventListener('visibilitychange', onVis);
  addEventListener('focus', onFocus);
  try { navigator.audioSession?.addEventListener?.('statechange', onInterrupt); } catch {}
  let statsTimer = 0;
  const syncState = () => {
    const st = ctx.state;
    if (st === 'closed') {
      banner(false); arm(false);
      document.removeEventListener('visibilitychange', onVis);
      removeEventListener('focus', onFocus);
      try { navigator.audioSession?.removeEventListener?.('statechange', onInterrupt); } catch {}
      clearInterval(statsTimer); statsTimer = 0; return;
    }
    if (st === 'running' && prevState !== 'running') requestResync();
    prevState = st;
    const need = st !== 'running';
    banner(need); arm(need);
  };
  const resume = () => {
    setPlaybackSession();
    if (ctx.state === 'running' || ctx.state === 'closed') return;
    try {
      const p = ctx.resume();
      if (p && typeof p.then === 'function') {
        p.then(() => { requestResync(); say(`audio ${ctx.state} ${ctx.sampleRate} Hz`); syncState(); }).catch(() => {});
      }
    } catch {}
  };
  ctx.onstatechange = syncState;
  syncState();
  resume();
  let ticks = 0, lastBad = 0;
  statsTimer = setInterval(() => {                                            // the first minute every 5 s, then only when it got worse
    if (ctx.state === 'closed') { clearInterval(statsTimer); statsTimer = 0; return; }
    const sil = Atomics.load(H, 4), res = Atomics.load(H, 5), ov = Atomics.load(H, 9);
    const bad = sil + res + ov;
    if (ticks++ < 12 || bad !== lastBad) say(`audio ${ctx.state}: mixed ${Atomics.load(H, 0)} played ${Atomics.load(H, 1)} frames, silence ${sil}, resyncs ${res} (skipped ${Atomics.load(H, 8)}), overwritten ${ov}, peak ${Atomics.load(H, 6)}/32767, clipped ${Atomics.load(H, 7)}`);
    lastBad = bad;
  }, 5000);
  window.rnAudioCtx = ctx;
  return { ctx, node, resume };
}
window.startAudio = startAudio;
