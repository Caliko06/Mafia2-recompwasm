'use strict';
// Moves one snapshot between OPFS and the shared wasm memory (web/snap.js snapPipe). A FileSystemSyncAccessHandle reads and
// writes that memory in place, so neither a save nor a restore ever holds the ~600 MB file in JS.
// Pre-copy mode (visible saves): precopy() writes non-zero guest pages while the game runs; during the stop run() diffs
// pages in WASM SIMD (epoch.wasm) and stages only changed pages + host sections into a reusable bounded buffer; end()
// finalizes Format 1 (raw, default) or Format 2 (RNZ2 block-compressed, opt-in) in the background after the game resumes.
// load() transparently reads both Format 1 ("RNSN") and Format 2 ("RNZ2").
const RING = 1024, HEAD = 0, TAIL = 1, BYTES = 2, FAILED = 3, ENTRIES = 4, PIECE = 4 << 20;   // as in web/snap.js
const PC_PAD = 1 << 20, RNZ2_MAGIC = 0x325a4e52, RNZ2_BLOCK = 256 << 10;
importScripts('release.js', 'epoch_read.js');              // a commit of the epoch log reads like a file (commitStream)
let dir, handle = null, tmp = null, file = '', warming = false, scratch = null, fmt = 1;
let workMem = null, workX = null, workU8 = null, work32 = null, workTable = null, workOut = null, workChunk = null, zeroHash = 0n;
let stageBuf = null, pc = null;
const WORK_LIST = 65536, WORK_OUT = 73728, WORK_TABLE = 81920, WORK_CHUNK = 1 << 20;
const pieces = (n, f) => { for (let o = 0; o < n; o += PIECE) f(o, Math.min(PIECE, n - o)); };

// All of buf at `at`, or a throw. An engine whose handles refuse shared memory goes through one PIECE of its own.
function move(buf, at) {
  let n;
  if (!scratch) {
    try { n = tmp ? handle.write(buf, { at }) : handle.read(buf, { at }); }
    catch (e) { if (e.name !== 'TypeError') throw e; scratch = new Uint8Array(PIECE); }
  }
  if (scratch) {
    const s = scratch.subarray(0, buf.length);
    if (tmp) { s.set(buf); n = handle.write(s, { at }); } else { n = handle.read(s, { at }); buf.set(s); }
  }
  if (n !== buf.length) throw Error(`short ${tmp ? 'write' : 'read'}: ${n} of ${buf.length} bytes at ${at}`);
}
function rawRead(buf, at) {
  const n = handle.read(buf, { at });
  if (n !== buf.length) throw Error(`short read: ${n} of ${buf.length} bytes at ${at}`);
}
// Single disk-write + ring-byte counter used by precopy() and direct run().
function moveCount(buf, at, r, k) {
  move(buf, at);
  Atomics.add(r, BYTES, k);
}
function ensureWork(module) {
  if (workX) return;
  workMem = new WebAssembly.Memory({ initial: 128, maximum: 128, shared: true });
  workX = new WebAssembly.Instance(module, { env: { memory: workMem } }).exports;
  workU8 = new Uint8Array(workMem.buffer);
  work32 = new Uint32Array(workMem.buffer);
  workTable = new BigUint64Array(workMem.buffer, WORK_TABLE, 1024);
  workOut = new Uint32Array(workMem.buffer, WORK_OUT, 1024);
  workChunk = new Uint8Array(workMem.buffer, WORK_CHUNK, PIECE);
  for (let i = 0; i < 1024; i++) work32[(WORK_LIST >> 2) + i] = WORK_CHUNK + i * 4096;
  workChunk.fill(0, 0, 4096);
  workTable[0] = 0n;
  workX.scan(WORK_LIST, 0, 1, WORK_CHUNK, WORK_TABLE, WORK_OUT);
  zeroHash = workTable[0];
}
function ensureStage(need, cap) {
  if (stageBuf && stageBuf.length >= need) return stageBuf;
  let next = stageBuf ? stageBuf.length : (16 << 20);
  while (next < need) next = Math.min(cap, next * 2);
  if (next < need) next = need;
  const b = new Uint8Array(next);
  if (stageBuf && pc?.stageUsed) b.set(stageBuf.subarray(0, pc.stageUsed));
  stageBuf = b;
  return stageBuf;
}
function planPush(plan, k, dst, off, len) {
  const prev = plan.length ? plan[plan.length - 1] : null;
  if (prev && prev.k === k && prev.dst + prev.len === dst && prev.off + prev.len === off) {
    prev.len += len;
    return;
  }
  plan.push({ k, dst, off, len });
}
function stagePush(dstAt, srcU8) {
  const n = srcU8.length;
  if (pc.stageUsed + n <= pc.stageCap) {
    ensureStage(pc.stageUsed + n, pc.stageCap).set(srcU8, pc.stageUsed);
    planPush(pc.plan, 0, dstAt, pc.stageUsed, n);
    pc.stageUsed += n;
  } else {
    const slots = (n + 4095) >>> 12;
    const diskOff = pc.pad + pc.nextSlot * 4096;
    pc.nextSlot += slots;
    pieces(n, (o, k) => move(srcU8.subarray(o, o + k), diskOff + o));
    planPush(pc.plan, 1, dstAt, diskOff, n);
  }
}

// Exact Format 1 FNV-1a 64-bit hash (host/snap.c fnv64) over 8-byte words + tail bytes, using exact 32-bit split math.
// Prime 1099511628211 = 0x100000001b3 = (2^40) + 435.
function fnv64Init() { return { lo: 0x84222325, hi: 0xcbf29ce4, rem: new Uint8Array(8), remLen: 0 }; }
function fnv64Mul(st) {
  const lo = st.lo >>> 0, hi = st.hi >>> 0;
  const p = lo * 435;
  st.lo = Math.imul(lo, 435) >>> 0;
  st.hi = (Math.imul(hi, 435) + (lo << 8) + Math.floor(p / 4294967296)) >>> 0;
}
function fnv64Update(st, buf) {
  let i = 0, n = buf.length;
  if (st.remLen) {
    while (i < n && st.remLen < 8) st.rem[st.remLen++] = buf[i++];
    if (st.remLen === 8) {
      const r = st.rem;
      st.lo = (st.lo ^ (r[0] | (r[1] << 8) | (r[2] << 16) | (r[3] << 24))) >>> 0;
      st.hi = (st.hi ^ (r[4] | (r[5] << 8) | (r[6] << 16) | (r[7] << 24))) >>> 0;
      fnv64Mul(st);
      st.remLen = 0;
    }
  }
  const end8 = n - ((n - i) & 7);
  for (; i < end8; i += 8) {
    st.lo = (st.lo ^ (buf[i] | (buf[i + 1] << 8) | (buf[i + 2] << 16) | (buf[i + 3] << 24))) >>> 0;
    st.hi = (st.hi ^ (buf[i + 4] | (buf[i + 5] << 8) | (buf[i + 6] << 16) | (buf[i + 7] << 24))) >>> 0;
    fnv64Mul(st);
  }
  while (i < n) st.rem[st.remLen++] = buf[i++];
}
function fnv64Finish(st) {
  for (let i = 0; i < st.remLen; i++) { st.lo = (st.lo ^ st.rem[i]) >>> 0; fnv64Mul(st); }
  st.remLen = 0;
  const out = new Uint8Array(8), v = new DataView(out.buffer);
  v.setUint32(0, st.lo, true); v.setUint32(4, st.hi, true);
  return out;
}

// Deflate-raw helpers for versioned Format 2 ("RNZ2") snapshots.
async function deflateBlock(u8) {
  const cs = new CompressionStream('deflate-raw');
  const outP = new Response(cs.readable).arrayBuffer();
  const w = cs.writable.getWriter();
  await w.write(u8);
  await w.close();
  return new Uint8Array(await outP);
}
async function inflateBlock(u8) {
  const ds = new DecompressionStream('deflate-raw');
  const outP = new Response(ds.readable).arrayBuffer();
  const w = ds.writable.getWriter();
  await w.write(u8);
  await w.close();
  return new Uint8Array(await outP);
}
function makeRnz2Reader(rawHandle) {
  const hdr = new Uint8Array(32);
  if (rawHandle.read(hdr, { at: 0 }) !== 32) throw Error('RNZ2 truncated header');
  const dv = new DataView(hdr.buffer);
  const version = dv.getUint32(4, true), codec = dv.getUint32(8, true), blockSize = dv.getUint32(12, true);
  const rawSize = dv.getFloat64(16, true), tableOff = dv.getFloat64(24, true);
  if (version !== 2 || codec !== 1 || !blockSize) throw Error(`RNZ2 unsupported v${version}/c${codec}`);
  const nBlocks = Math.ceil(rawSize / blockSize);
  const tbl = new Uint8Array(nBlocks * 16);
  if (rawHandle.read(tbl, { at: tableOff }) !== tbl.length) throw Error('RNZ2 truncated block table');
  const tv = new DataView(tbl.buffer);
  const offs = new Float64Array(nBlocks), clens = new Uint32Array(nBlocks), rlens = new Uint32Array(nBlocks);
  for (let i = 0; i < nBlocks; i++) {
    offs[i] = tv.getFloat64(i * 16, true);
    clens[i] = tv.getUint32(i * 16 + 8, true);
    rlens[i] = tv.getUint32(i * 16 + 12, true);
  }
  let cacheIdx = -1, cacheData = null;
  async function getBlock(bi) {
    if (bi === cacheIdx) return cacheData;
    const raw = new Uint8Array(clens[bi]);
    if (rawHandle.read(raw, { at: offs[bi] }) !== raw.length) throw Error('RNZ2 short block read');
    cacheData = clens[bi] === rlens[bi] ? raw : await inflateBlock(raw);
    if (cacheData.length !== rlens[bi]) throw Error('RNZ2 block length mismatch');
    cacheIdx = bi;
    return cacheData;
  }
  return {
    size: rawSize,
    async readAsync(dst, at) {
      let done = 0;
      while (done < dst.length) {
        const pos = at + done, bi = Math.floor(pos / blockSize), bo = pos - bi * blockSize;
        const blk = await getBlock(bi);
        const m = Math.min(dst.length - done, blk.length - bo);
        dst.set(blk.subarray(bo, bo + m), done);
        done += m;
      }
    },
    close: () => rawHandle.close(),
  };
}

// While the module compiles, the file goes through the system's page cache: the restore then reads it from there. It costs one PIECE here.
async function warm(size) {
  const b = new Uint8Array(PIECE);
  warming = true;
  for (let at = 0; warming && at < size; at += PIECE) { handle.read(b, { at }); await new Promise(r => setTimeout(r)); }
}

// Reads bytes from plan[idx..] into a flat buffer of `need` bytes (using ioBuf for disk pieces).
function makePlanCursor(plan, ioBuf) {
  let pi = 0, po = 0;
  return {
    readInto(dst, need) {
      let written = 0;
      while (written < need && pi < plan.length) {
        const e = plan[pi], avail = e.len - po, take = Math.min(need - written, avail);
        if (e.k === 0) {
          dst.set(stageBuf.subarray(e.off + po, e.off + po + take), written);
        } else {
          let left = take, off = e.off + po;
          while (left > 0) {
            const c = Math.min(left, ioBuf.length), sub = ioBuf.subarray(0, c);
            rawRead(sub, off);
            dst.set(sub, written);
            written += c; off += c; left -= c;
          }
          po += take;
          if (po === e.len) { pi++; po = 0; }
          continue;
        }
        written += take; po += take;
        if (po === e.len) { pi++; po = 0; }
      }
      return written;
    },
  };
}

const ops = {
  async load(m) {
    const raw = await (await dir.getFileHandle(m.file)).createSyncAccessHandle({ mode: 'read-only' });
    const size = raw.getSize();
    if (size >= 32) {
      const m4 = new Uint32Array(1);
      if (raw.read(m4, { at: 0 }) === 4 && m4[0] === RNZ2_MAGIC) {
        handle = makeRnz2Reader(raw);
        return handle.size;
      }
    }
    handle = raw;
    warm(size).catch(() => {});
    return size;
  },
  async epoch(m) {
    const open = async f => (await dir.getFileHandle(f)).createSyncAccessHandle({ mode: 'read-only' }), meta = await open('epoch.meta');
    const c = readCommit(meta, m.at);
    meta.close();
    if (!c || c.seq !== m.seq) throw Error('that commit is gone');
    const pages = await open('epoch.pages'), s = commitStream(pages, c, m.module, await inflate(c));
    handle = { read: s.read, close: () => pages.close() };
    return s.size;
  },
  async save(m) {                       // the room is claimed here, before the game stops: a full disk costs no pause
    file = m.file;
    fmt = m.fmt === 2 ? 2 : 1;
    pc = null;
    tmp = await dir.getFileHandle(file + '.tmp', { create: true });
    handle = await tmp.createSyncAccessHandle();
    if (m.size > 0) handle.truncate(m.size);
  },
  precopy({ memory, ring, base, bytes, module, stageCap }) {
    ensureWork(module);
    const t0 = performance.now();
    const npages = bytes >>> 12;
    const r = new Int32Array(ring);
    const gameU8 = new Uint8Array(memory.buffer);
    pc = {
      base, bytes, npages,
      hash: new BigUint64Array(npages),
      slot: new Int32Array(npages).fill(-1),
      nextSlot: 0,
      pad: PC_PAD,
      stageCap: stageCap || (64 << 20),
      plan: [],
      stageUsed: 0,
    };
    // Pass 1: hash & write all non-zero pages while the game runs at full speed.
    for (let p0 = 0; p0 < npages; p0 += 1024) {
      const cnt = Math.min(1024, npages - p0);
      workChunk.set(gameU8.subarray(base + p0 * 4096, base + (p0 + cnt) * 4096));
      workTable.fill(zeroHash ^ 1n, 0, cnt);
      workX.scan(WORK_LIST, 0, cnt, WORK_CHUNK, WORK_TABLE, WORK_OUT);
      let j = 0;
      while (j < cnt) {
        if (workTable[j] === zeroHash) { pc.hash[p0 + j] = zeroHash; j++; continue; }
        const a = j, slot0 = pc.nextSlot;
        while (j < cnt && workTable[j] !== zeroHash) {
          pc.hash[p0 + j] = workTable[j];
          pc.slot[p0 + j] = pc.nextSlot++;
          j++;
        }
        const k = (j - a) * 4096;
        moveCount(workChunk.subarray(a * 4096, j * 4096), pc.pad + slot0 * 4096, r, k);
      }
    }
    const p1Ms = performance.now() - t0;
    // Pass 2 (warm-up): write pages that changed during Pass 1 so the stop only sees <1% dirty pages.
    if (p1Ms > 40) {
      for (let p0 = 0; p0 < npages; p0 += 1024) {
        const cnt = Math.min(1024, npages - p0);
        workChunk.set(gameU8.subarray(base + p0 * 4096, base + (p0 + cnt) * 4096));
        workTable.set(pc.hash.subarray(p0, p0 + cnt), 0);
        const nCh = workX.scan(WORK_LIST, 0, cnt, WORK_CHUNK, WORK_TABLE, WORK_OUT);
        for (let c = 0; c < nCh; c++) {
          const j = (workOut[c] - WORK_CHUNK) >>> 12, p = p0 + j, h = workTable[j];
          if (h === zeroHash) { pc.hash[p] = zeroHash; pc.slot[p] = -1; }
          else {
            if (pc.slot[p] < 0) pc.slot[p] = pc.nextSlot++;
            moveCount(workChunk.subarray(j * 4096, (j + 1) * 4096), pc.pad + pc.slot[p] * 4096, r, 4096);
            pc.hash[p] = h;
          }
        }
      }
    }
    return { pages: pc.nextSlot, ms: Math.round(performance.now() - t0) };
  },
  async run({ memory, ring }) {
    const r = new Int32Array(ring);
    warming = false;
    const gameU8 = new Uint8Array(memory.buffer);
    try {
      for (let tail = 0; ;) {
        Atomics.wait(r, HEAD, tail);
        for (const head = Atomics.load(r, HEAD); tail !== head;) {
          const e = ENTRIES + 3 * (tail % RING), ptr = r[e] >>> 0, n = r[e + 1], at = r[e + 2] >>> 0;
          if (!n) return;
          if (tmp && pc) {
            // Stop-time diff: hash guest runs in WASM SIMD, stage ONLY dirty pages + non-guest chunks in RAM (0 disk writes).
            if (ptr >= pc.base && ptr + n <= pc.base + pc.bytes && ((ptr - pc.base) & 4095) === 0 && (n & 4095) === 0) {
              for (let off = 0; off < n; off += PIECE) {
                const len = Math.min(PIECE, n - off), cnt = len >>> 12, p0 = (ptr - pc.base + off) >>> 12;
                workChunk.set(gameU8.subarray(ptr + off, ptr + off + len));
                workTable.set(pc.hash.subarray(p0, p0 + cnt), 0);
                const nCh = workX.scan(WORK_LIST, 0, cnt, WORK_CHUNK, WORK_TABLE, WORK_OUT);
                // Fast O(1) path: no changed page in this 4 MiB chunk and slots are contiguous.
                if (nCh === 0 && pc.slot[p0] >= 0 && pc.slot[p0 + cnt - 1] === pc.slot[p0] + cnt - 1) {
                  let contig = true;
                  const s0 = pc.slot[p0];
                  for (let j = 1; j < cnt; j++) if (pc.slot[p0 + j] !== s0 + j) { contig = false; break; }
                  if (contig) { planPush(pc.plan, 1, at + off, pc.pad + s0 * 4096, len); continue; }
                }
                // Sparse changed indices in ascending order from workOut[0..nCh-1]: zero BigInt comparisons in JS.
                let ci = 0, nextCh = nCh ? ((workOut[0] - WORK_CHUNK) >>> 12) : cnt;
                for (let j = 0; j < cnt; j++) {
                  const p = p0 + j, dstAt = at + off + j * 4096;
                  if (j === nextCh) {
                    stagePush(dstAt, workChunk.subarray(j * 4096, (j + 1) * 4096));
                    nextCh = ++ci < nCh ? ((workOut[ci] - WORK_CHUNK) >>> 12) : cnt;
                  } else if (pc.slot[p] >= 0) {
                    planPush(pc.plan, 1, dstAt, pc.pad + pc.slot[p] * 4096, 4096);
                  } else {
                    stagePush(dstAt, workChunk.subarray(j * 4096, (j + 1) * 4096));
                  }
                }
              }
            } else {
              stagePush(at, gameU8.subarray(ptr, ptr + n));
            }
            Atomics.add(r, BYTES, n);
          } else if (!tmp && handle.readAsync) {
            for (let o = 0; o < n; o += PIECE) {
              const len = Math.min(PIECE, n - o);
              await handle.readAsync(new Uint8Array(memory.buffer, ptr + o, len), at + o);
              Atomics.add(r, BYTES, len);
            }
          } else {
            pieces(n, (o, k) => moveCount(new Uint8Array(memory.buffer, ptr + o, k), at + o, r, k));
          }
          Atomics.store(r, TAIL, ++tail);
        }
      }
    } catch (e) { Atomics.store(r, FAILED, 1); throw e; }
    finally { if (!tmp) { handle.close(); handle = null; } }       // a restore is over here
  },
  async end(m) {
    if (pc) {
      const plan = pc.plan;
      const ioBuf = scratch || (scratch = new Uint8Array(PIECE));
      const deferHash = Boolean(m.deferHash);
      // Relocate any rare disk-backed entry whose source offset lies before its destination offset.
      let spillAt = Math.max(m.size, pc.pad + pc.nextSlot * 4096);
      for (const e of plan) {
        if (e.k === 1 && e.off < e.dst) {
          const dstSpill = spillAt;
          for (let o = 0; o < e.len; o += ioBuf.length) {
            const c = Math.min(ioBuf.length, e.len - o), sub = ioBuf.subarray(0, c);
            rawRead(sub, e.off + o);
            move(sub, dstSpill + o);
          }
          e.off = dstSpill;
          spillAt += e.len;
        }
      }
      if (fmt === 2) {
        // Format 2 ("RNZ2"): compress 256 KiB blocks with deflate-raw in parallel batches; block 0 compressed last after hash patch.
        const nBlocks = Math.ceil(m.size / RNZ2_BLOCK);
        const offs = new Float64Array(nBlocks), clens = new Uint32Array(nBlocks), rlens = new Uint32Array(nBlocks);
        const cur = makePlanCursor(plan, ioBuf);
        const fnv = deferHash ? fnv64Init() : null;
        let outPos = 32;
        // Read block 0 first (holds 48-byte SnapHdr whose hash at 32..40 is patched after hashing).
        const b0Len = Math.min(RNZ2_BLOCK, m.size);
        const block0 = new Uint8Array(b0Len);
        cur.readInto(block0, b0Len);
        if (fnv && b0Len > 48) fnv64Update(fnv, block0.subarray(48));
        // Compress blocks 1..nBlocks-1 in batches of 4 concurrent streams.
        const BATCH = 4;
        for (let bi = 1; bi < nBlocks; bi += BATCH) {
          const jobs = [];
          for (let j = 0; j < BATCH && bi + j < nBlocks; j++) {
            const idx = bi + j, rlen = Math.min(RNZ2_BLOCK, m.size - idx * RNZ2_BLOCK);
            const raw = new Uint8Array(rlen);
            cur.readInto(raw, rlen);
            if (fnv) fnv64Update(fnv, raw);
            jobs.push(deflateBlock(raw).then(comp => ({ idx, raw, comp, rlen })));
          }
          const done = await Promise.all(jobs);
          for (const { idx, raw, comp, rlen } of done) {
            const use = comp.length < rlen * 0.96 ? comp : raw;
            offs[idx] = outPos; clens[idx] = use.length; rlens[idx] = rlen;
            move(use, outPos);
            outPos += use.length;
          }
        }
        const finalHash = fnv ? fnv64Finish(fnv) : m.hash;
        block0.set(finalHash, 32);
        const comp0 = await deflateBlock(block0);
        const use0 = comp0.length < b0Len * 0.96 ? comp0 : block0;
        offs[0] = outPos; clens[0] = use0.length; rlens[0] = b0Len;
        move(use0, outPos);
        outPos += use0.length;
        // Write block table & 32-byte RNZ2 header.
        const tableOff = outPos, tbl = new Uint8Array(nBlocks * 16), tv = new DataView(tbl.buffer);
        for (let i = 0; i < nBlocks; i++) {
          tv.setFloat64(i * 16, offs[i], true);
          tv.setUint32(i * 16 + 8, clens[i], true);
          tv.setUint32(i * 16 + 12, rlens[i], true);
        }
        move(tbl, tableOff);
        const hdr = new Uint8Array(32), dv = new DataView(hdr.buffer);
        dv.setUint32(0, RNZ2_MAGIC, true); dv.setUint32(4, 2, true); dv.setUint32(8, 1, true); dv.setUint32(12, RNZ2_BLOCK, true);
        dv.setFloat64(16, m.size, true); dv.setFloat64(24, tableOff, true);
        move(hdr, 0);
        handle.truncate(tableOff + tbl.length);
      } else {
        // Format 1 ("RNSN", byte-for-byte identical to main): assemble sequentially in-place.
        const fnv = deferHash ? fnv64Init() : null;
        for (const e of plan) {
          if (e.k === 0) {
            const view = stageBuf.subarray(e.off, e.off + e.len);
            if (fnv) {
              const skip = e.dst < 48 ? Math.min(e.len, 48 - e.dst) : 0;
              if (skip < e.len) fnv64Update(fnv, view.subarray(skip));
            }
            pieces(e.len, (o, k) => move(view.subarray(o, o + k), e.dst + o));
          } else {
            for (let o = 0; o < e.len; o += ioBuf.length) {
              const c = Math.min(ioBuf.length, e.len - o), sub = ioBuf.subarray(0, c);
              rawRead(sub, e.off + o);
              if (fnv) {
                const pos = e.dst + o, skip = pos < 48 ? Math.min(c, 48 - pos) : 0;
                if (skip < c) fnv64Update(fnv, sub.subarray(skip));
              }
              if (e.off !== e.dst) move(sub, e.dst + o);
            }
          }
        }
        const finalHash = fnv ? fnv64Finish(fnv) : m.hash;
        move(finalHash, 32);
        handle.truncate(m.size);
      }
      pc = null;
      if (m.flush) handle.flush();
      handle.close(); handle = null;
      return;
    }
    // Non-precopy path (hidden tab / legacy): optionally compress if fmt === 2, else write Format 1 tail.
    if (m.stage) pieces(m.stage.length, (o, k) => move(m.stage.subarray(o, o + k), m.stageAt + o));
    move(m.hash, 32);
    handle.truncate(m.size);
    if (m.flush) handle.flush();
    handle.close(); handle = null;
  },
  async commit() { await tmp.move(dir, file); tmp = null; },
  abort() { return drop(); },
};
async function drop() {
  warming = false; pc = null;
  try { handle?.close(); } catch {}
  handle = null;
  if (tmp) await dir.removeEntry(file + '.tmp').catch(() => {});
  tmp = null;
}
onmessage = async ({ data }) => {
  try {
    dir ||= await (await navigator.storage.getDirectory()).getDirectoryHandle(rnOwnName('snap'), { create: true });
    postMessage({ value: await ops[data.op](data) });
  } catch (e) {
    await drop();
    postMessage({ error: e.name || 'Error', message: e.message });
  }
};
