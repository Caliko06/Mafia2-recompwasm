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
    const { sab, hdr, ring, size, target, high, ratio, warp } = o.processorOptions;
    this.warp = warp ? new Uint32Array(sab, warp, 1) : null;   // bullet time (host/win32.c warp_cur): the mixer's clock runs at q16/65536
    this.ratio = ratio || 1; this.frac = 0;       // mixer frames per output frame (44100 / device rate)
    this.h = new Uint32Array(sab, hdr, 12);
    this.r = new Float32Array(sab, ring, 2 * size);
    this.size = size; this.target = target; this.high = high; this.synced = false; this.quiet = 0; this.ramp = 1;
    this.lastL = 0; this.lastR = 0;
    this.port.onmessage = e => {
      if (e.data && e.data.type === 'resync') { this.synced = false; this.ramp = 0; this.frac = 0; }
    };
  }
  process(_, outputs) {
    const out = outputs[0];
    if (!out || !out[0]) return true;
    const L = out[0], R = out[1] || null, n = L.length, h = this.h;
    const w = Atomics.load(h, 0);
    let t = Atomics.load(h, 1);
    if (!w) { L.fill(0); if (R) R.fill(0); this.lastL = 0; this.lastR = 0; return true; }          // the game has not opened DirectSound yet
    let fill = (w - t) | 0;
    if (!this.synced || fill > this.high || fill < -this.size) {          // first block, or the clocks drifted apart
      if (this.synced) { Atomics.add(h, 5, 1); if (fill > this.high) Atomics.add(h, 8, fill - this.target); }
      t = w > this.target ? ((w - this.target) >>> 0) : 0; this.frac = 0; fill = (w - t) | 0; this.synced = true;
      this.ramp = 0;                                          // 3 ms fade: the jump is a step, not a click
    }
    let peak = 0, sil = 0;
    // Dynamic Rate Control (RetroArch/Dolphin technique): nudge resampling ratio by at most +-0.4% (<7 cents, inaudible)
    // whenever fill drifts >256 frames from target, preventing CoreAudio/monotonic clock skew from ever causing resync skips.
    let effRatio = this.ratio;
    if (this.warp) { const q = Atomics.load(this.warp, 0); if (q && q !== 65536) effRatio *= q / 65536; }   // slower and lower, like the world
    const err = fill - this.target;
    Atomics.store(h, 10, fill > 0 ? fill : 0);
    if (Math.abs(err) > Atomics.load(h, 11)) Atomics.store(h, 11, Math.abs(err));
    if (err > 256 || err < -256) {
      const nudge = Math.max(-0.004, Math.min(0.004, err * 1.5e-5));
      effRatio *= 1 + nudge;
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
        this.lastL *= 0.85; this.lastR *= 0.85;
        if (Math.abs(this.lastL) < 1e-5) this.lastL = 0;
        if (Math.abs(this.lastR) < 1e-5) this.lastR = 0;
        if (R) { L[k] = this.lastL; R[k] = this.lastR; } else { L[k] = 0.5 * (this.lastL + this.lastR); }
        sil++; this.ramp = 0; this.frac = 0; t = (w - 1) >>> 0; continue;
      }
      if (this.ramp < 1) { this.ramp = Math.min(1, this.ramp + 1 / 128); lv *= this.ramp; rv *= this.ramp; }
      this.lastL = lv; this.lastR = rv;
      if (R) { L[k] = lv; R[k] = rv; } else { L[k] = 0.5 * (lv + rv); }
      const m = Math.max(Math.abs(lv), Math.abs(rv)) * 32767 | 0;
      if (m > peak) peak = m;
    }
    if (sil) Atomics.add(h, 4, sil);
    Atomics.store(h, 1, t);
    if (peak > Atomics.load(h, 6)) Atomics.store(h, 6, peak);
    return true;
  }
}
registerProcessor('mafia-ring', RingPlayer);
`;

// No sound is never a stop: a browser without AudioWorklet, a refused worklet module or a context the browser will not make
// resolves null with one log line, and the game plays on mute (web/index.html).
async function startAudio(M, log) {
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
    const target = 1024;   // 23 ms desktop, 35 ms mobile jitter margin
    node = new AudioWorkletNode(ctx, 'mafia-ring', {
      numberOfInputs: 0, outputChannelCount: [2],
      processorOptions: { sab: M.HEAPU8.buffer, hdr, ring: H[2], size: H[3], target, high: 6144, ratio: 44100 / ctx.sampleRate,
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
  return { ctx, node, resume };
}
window.startAudio = startAudio;
