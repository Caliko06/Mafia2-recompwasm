//! Standalone module assembly (P1-TURBO: x87 globals, slim multi-value ABI, per-site call_indirect,
//! WASM EH try_table/throw, metadata.code.branch_hint), CRT bench drivers, and parallel compile.
use crate::fc::*;
use crate::front::*;
use crate::wasm::*;
use crate::x87::MATH;
use rustc_hash::{FxHashMap, FxHashSet};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Barrier, Mutex};

#[derive(Clone, Copy, Debug)]
pub struct TurboOpts {
    pub observe: bool,
    pub use_eh: bool,
    pub persite_icall: bool,
    pub slim_abi: bool,
    pub branch_hints: bool,
    /// inline leaf callees of at most this many x86 instructions at direct call sites (0 = off)
    pub inline_max: usize,
    /// verified CRT memcpy/memmove/memset/strlen become wasm bulk-memory / SIMD128
    pub intrinsics: bool,
    /// DR1 100% bit-exact superopt passes (EFLAGS dead-op elision, extended fusion, addr_fold everywhere, push coalescing, SIMD splat, NaN hints)
    pub superopt: bool,
    /// Native float width conversions. Invalid arithmetic still returns the x86 indefinite NaN.
    pub fast_nan: bool,
    /// Optional guest base override for standalone emit (default G_BASE = 0xf9ff_0000)
    pub base_override: Option<u32>,
}

impl Default for TurboOpts {
    fn default() -> Self {
        TurboOpts {
            observe: false,
            use_eh: true,
            persite_icall: true,
            slim_abi: true,
            branch_hints: true,
            inline_max: 0,
            intrinsics: false,
            superopt: false,
            fast_nan: false,
            base_override: None,
        }
    }
}

impl TurboOpts {
    /// fill cfg.snippets / cfg.intr for the module that compiles `entries`
    pub fn add_inlining(&self, im: &Image, cfg: &mut ModCfg, entries: &[u32], nth: usize) {
        if self.inline_max == 0 && !self.intrinsics {
            return;
        }
        let intr = if self.intrinsics { crate::inline::intrinsics_of(im, entries) } else { Default::default() };
        let math_intr = if self.intrinsics { crate::inline::math_intrinsics_of(im, entries) } else { Default::default() };
        cfg.snippets = crate::inline::build_table(im, cfg, entries, &intr, self.inline_max, nth);
        cfg.intr = Arc::new(intr);
        cfg.math_intr = Arc::new(math_intr);
    }
}

pub struct FnOut {
    pub e: u32,
    pub ok: Result<(), Vec<String>>,
    pub approx: bool,
    pub ninsn: usize,
    pub body: Vec<u8>,
    pub rel: Vec<Rel>,
    pub rel_base: usize,
    pub sig: (i32, i32),
    /// A failed function whose x87 signature is unknown: its C thunk pops by what ftop did, never by `sig`.
    pub sig_unknown: bool,
    pub abi: Abi,
    pub flags_in: u8,
    pub foreign: Vec<u32>,
    pub hints: Vec<(usize, u8)>,
    pub irreducible: bool,
    pub inlined: u32,
    /// The resumable variant of this function (obj builds): where a snapshot restore resumes its live frames.
    /// Its resumable variant (obj builds), or for a function that did not lift (C), one fragment per return site.
    pub var: Vec<VarOut>,
    /// Return sites asked of the variants (resume_roots), kept or not.
    pub var_asked: u32,
}

/// A resumable variant (fc.rs Abi::Resume): its body and the return sites parameter k selects, in k order.
pub struct VarOut {
    pub e: u32,
    /// x87 values it leaves at its return (x2w_renter_<nin>_<nout>).
    pub nout: i32,
    pub body: Vec<u8>,
    pub rel: Vec<crate::wasm::Rel>,
    pub rel_base: usize,
    pub hints: Vec<(usize, u8)>,
    pub roots: Vec<u32>,
    pub nin: Vec<u8>,
}

/// The return sites each function resumes at. A snapshot stops a thread only in a blocking wait (host/snap.c
/// snap_park_api); the return sites seen on such stacks are the `live` lines of the late lists. A function with one gets a
/// variant resumable at every return site it has, so another of its calls being live in another scene needs no new line;
/// a function that runs as C gets a fragment per live site (phase 2).
fn resume_roots(live: &FxHashSet<u32>, lifted: bool, calls: &[u32]) -> Vec<u32> {
    if !calls.iter().any(|r| live.contains(r)) {
        return vec![];
    }
    if lifted { calls.to_vec() } else { calls.iter().copied().filter(|r| live.contains(r)).collect() }
}

/// Compile the resumable variant `e` with these resume sites (a fragment when `sites` is `[e]`).
fn compile_var(cx: &mut Cx, e: u32, sites: Vec<u32>) -> Option<VarOut> {
    for foreign in [false, true] {
        let mut v = FnCompiler::new(cx, e, foreign);
        v.resume = sites.clone();
        let vr = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            v.analyze(cx)?;
            v.emit_body(cx, Abi::Resume)
        }));
        if let Ok(Ok(body)) = vr {
            let rel = v.c.rel.clone().unwrap_or_default();
            return Some(VarOut { e, nout: v.sig.1, body, rel, rel_base: v.rel_base, hints: v.hints, roots: v.resume, nin: v.resume_nin });
        }
    }
    None
}

pub fn threads(jobs: usize) -> usize {
    if jobs > 0 {
        return jobs;
    }
    if let Ok(v) = std::env::var("RAYON_NUM_THREADS") {
        if let Ok(n) = v.parse::<usize>() {
            if n > 0 {
                return n;
            }
        }
    }
    std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4)
}

/// compile one function the way Module.build / census do; panics become emitter errors
pub fn compile_one(cx: &mut Cx, e: u32, want_sig: bool) -> FnOut {
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| compile_fn(cx, e)));
    let mut out = FnOut {
        e,
        ok: Ok(()),
        approx: false,
        ninsn: 0,
        body: vec![],
        rel: vec![],
        rel_base: 0,
        sig: (0, 0),
        sig_unknown: false,
        abi: Abi::Full,
        flags_in: 0,
        foreign: vec![],
        hints: vec![],
        irreducible: false,
        inlined: 0,
        var: vec![],
                        var_asked: 0,
    };
    match r {
        Ok(Ok((fc, body))) => {
            out.approx = fc.approx;
            out.ninsn = fc.ninsn;
            out.body = body;
            out.rel = fc.c.rel.clone().unwrap_or_default();
            out.rel_base = fc.rel_base;
            out.sig = fc.sig;
            out.abi = fc.abi;
            out.flags_in = fc.flags_in;
            out.foreign = fc.foreign_targets.iter().copied().collect();
            out.hints = fc.hints;
            out.irreducible = fc.irreducible;
            out.inlined = fc.inlined;
        }
        Ok(Err((Unsup(v), n))) => {
            out.ok = Err(v);
            out.ninsn = n;
        }
        Err(p) => {
            let msg = p
                .downcast_ref::<&str>()
                .map(|s| s.to_string())
                .or_else(|| p.downcast_ref::<String>().cloned())
                .unwrap_or_default();
            out.ok = Err(vec![format!("emitter-error:panic:{}", &msg[..msg.len().min(60)])]);
        }
    }
    if want_sig && out.ok.is_err() {
        let s = cx.x87sig(e);
        out.sig_unknown = s.is_none();
        out.sig = s.unwrap_or((0, 0));
    }
    out
}

/// Compile `entries` on `jobs` threads sharing a lock-free SharedSigs table (zero redundant x87sig work).
pub fn par_compile(im: &Image, cfg: &ModCfg, entries: &[u32], jobs: usize, chunks: usize, want_sig: bool) -> Vec<FnOut> {
    let chunks = chunks.max(1).min(entries.len().max(1));
    let shared = SharedSigs::new(im);
    let next = AtomicUsize::new(0);
    let results: Mutex<Vec<Option<FnOut>>> = Mutex::new((0..entries.len()).map(|_| None).collect());
    std::thread::scope(|s| {
        for _ in 0..threads(jobs).min(chunks) {
            let shared = Arc::clone(&shared);
            s.spawn_scoped_big(|| {
                let mut cx = Cx::with_shared(im, cfg.clone(), shared);
                loop {
                    let k = next.fetch_add(1, Ordering::Relaxed);
                    if k >= chunks {
                        break;
                    }
                    let mut local = vec![];
                    let mut j = k;
                    while j < entries.len() {
                        local.push((j, compile_one(&mut cx, entries[j], want_sig)));
                        j += chunks;
                    }
                    let mut r = results.lock().unwrap();
                    for (j, o) in local {
                        r[j] = Some(o);
                    }
                }
            });
        }
    });
    results.into_inner().unwrap().into_iter().map(|x| x.unwrap()).collect()
}

/// Callees whose returned flags are consumed, by the caller or by its next callee (x86 CRT x87 helpers:
/// `call _fload; call _CIacos_x87` tests ZF of the first in the second). Direct functions never write flags home,
/// so these have to stay lifted C.
pub fn flag_producers(im: &Image, cfg: &ModCfg, entries: &[u32], jobs: usize) -> FxHashSet<u32> {
    let next = AtomicUsize::new(0);
    type Found = (FxHashSet<u32>, FxHashSet<u32>, Vec<(u32, u32)>);
    let found: Mutex<Found> = Default::default();
    std::thread::scope(|s| {
        for _ in 0..threads(jobs) {
            s.spawn_scoped_big(|| {
                let mut cx = Cx::new(im, cfg.clone());
                loop {
                    let k = next.fetch_add(64, Ordering::Relaxed);
                    if k >= entries.len() {
                        break;
                    }
                    for &e in &entries[k..entries.len().min(k + 64)] {
                        let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                            let mut fc = FnCompiler::new(&mut cx, e, false);
                            if fc.build(&mut cx).is_ok() && fc.x87_decode().is_ok() {
                                let _ = fc.flags(cfg.observe); // same flag liveness as the compile (fc.rs emit)
                            }
                            (fc.flags_in, fc.flags_read, fc.call_chain)
                        }));
                        let Ok((fin, read, chain)) = r else { continue };
                        if fin != 0 || !read.is_empty() || !chain.is_empty() {
                            let mut g = found.lock().unwrap();
                            if fin != 0 {
                                g.0.insert(e);
                            }
                            g.1.extend(read);
                            g.2.extend(chain);
                        }
                    }
                }
            });
        }
    });
    let (readers, mut producers, chain) = found.into_inner().unwrap();
    producers.extend(chain.iter().filter(|(_, b)| readers.contains(b)).map(|&(a, _)| a));
    producers
}

/// Whole-module `no_sse` propagation: returns the set of functions in `entries` proven never to
/// touch any XMM register (locally or transitively through direct calls).
pub fn compute_no_sse(entries: &[u32], summaries: &[Option<SseSummary>]) -> FxHashSet<u32> {
    let n = entries.len();
    let mut idx_of: FxHashMap<u32, usize> = FxHashMap::with_capacity_and_hasher(n, Default::default());
    for (k, &e) in entries.iter().enumerate() {
        idx_of.insert(e, k);
    }
    let mut uses_sse = vec![true; n];
    let mut callers: Vec<Vec<usize>> = vec![vec![]; n];
    let mut queue: Vec<usize> = Vec::new();
    for (k, s) in summaries.iter().enumerate() {
        match s {
            None => queue.push(k),
            Some(s) => {
                if s.uses_sse || s.direct_targets.iter().any(|t| !idx_of.contains_key(t)) {
                    queue.push(k);
                } else {
                    uses_sse[k] = false;
                    for &t in &s.direct_targets {
                        callers[idx_of[&t]].push(k);
                    }
                }
            }
        }
    }
    while let Some(u) = queue.pop() {
        for &caller in &callers[u] {
            if !uses_sse[caller] {
                uses_sse[caller] = true;
                queue.push(caller);
            }
        }
    }
    let mut no_sse = FxHashSet::default();
    for (k, &e) in entries.iter().enumerate() {
        if !uses_sse[k] {
            no_sse.insert(e);
        }
    }
    no_sse
}

/// Sound interprocedural XMM live-out analysis across direct-call-only functions in one PE image.
/// Any address-taken, exported, entrypoint, c_only, mid_hook, or fallback-reachable function keeps 0xff (full flush).
/// Direct-only functions flush at `ret` ONLY the XMM regs any direct caller may read after calling them (typically 0x00!).
pub fn compute_xmm_live_out(im: &Image, cfg: &ModCfg, entries: &[u32], sums: &[Option<SseSummary>]) -> FxHashMap<u32, u8> {
    if cfg.observe || entries.len() < 16 {
        return FxHashMap::default();
    }
    let n = entries.len();
    let mut idx_of: FxHashMap<u32, usize> = FxHashMap::with_capacity_and_hasher(n, Default::default());
    for (k, &e) in entries.iter().enumerate() {
        idx_of.insert(e, k);
    }
    // 1. Conservative address-taken set: ANY 4-byte occurrence anywhere in the PE image + PE entry/exports + TSV "entry".
    let mut live_out = vec![0u8; n];
    for bytes in im.img.windows(4) {
        let v = u32::from_le_bytes(bytes.try_into().unwrap());
        if im.t0 <= v && v < im.t1 {
            if let Some(&k) = idx_of.get(&v) {
                live_out[k] = 0xff;
            }
        }
    }
    // PE header AddressOfEntryPoint and Export Table function RVAs
    if im.img.len() >= 0x40 {
        let pe = u32::from_le_bytes(im.img[0x3c..0x40].try_into().unwrap()) as usize;
        if pe + 0x80 <= im.img.len() && &im.img[pe..pe + 4] == b"PE\0\0" {
            let ep_rva = u32::from_le_bytes(im.img[pe + 0x28..pe + 0x2c].try_into().unwrap());
            if let Some(&k) = idx_of.get(&im.base.wrapping_add(ep_rva)) {
                live_out[k] = 0xff;
            }
            let exp_rva = u32::from_le_bytes(im.img[pe + 0x78..pe + 0x7c].try_into().unwrap()) as usize;
            let exp_sz = u32::from_le_bytes(im.img[pe + 0x7c..pe + 0x80].try_into().unwrap()) as usize;
            if exp_rva > 0 && exp_sz > 0 && exp_rva + 0x28 <= im.img.len() {
                let nfn = u32::from_le_bytes(im.img[exp_rva + 0x14..exp_rva + 0x18].try_into().unwrap()) as usize;
                let aof = u32::from_le_bytes(im.img[exp_rva + 0x1c..exp_rva + 0x20].try_into().unwrap()) as usize;
                for j in 0..nfn {
                    let off = aof + 4 * j;
                    if off + 4 <= im.img.len() {
                        let rva = u32::from_le_bytes(im.img[off..off + 4].try_into().unwrap());
                        if let Some(&k) = idx_of.get(&im.base.wrapping_add(rva)) {
                            live_out[k] = 0xff;
                        }
                    }
                }
            }
        }
    }
    for (k, &e) in entries.iter().enumerate() {
        if im.is_addr_taken(e)
            || matches!(im.funcs.get(&e), Some(2))
            || cfg.c_only.contains(&e)
            || cfg.mid_hooks.contains(&e)
            || sums[k].is_none()
        {
            live_out[k] = 0xff;
        }
        // Any direct E8/E9 target emitted from a failed (C fallback) function might be called via f_<va>(Ctx*)!
        if sums[k].is_none() && e >= im.base {
            let start = (e - im.base) as usize;
            let end_va = im.entry_after(e).unwrap_or(im.t1).min(e.saturating_add(65536));
            let end = (end_va.saturating_sub(im.base) as usize).min(im.img.len());
            if start < end && end >= start + 5 {
                for off in start..end - 4 {
                    let op = im.img[off];
                    if op == 0xe8 || op == 0xe9 {
                        let rel = i32::from_le_bytes(im.img[off + 1..off + 5].try_into().unwrap());
                        let tgt = (im.base + off as u32 + 5).wrapping_add(rel as u32);
                        if let Some(&tk) = idx_of.get(&tgt) {
                            live_out[tk] = 0xff;
                        }
                    }
                }
            }
        }
    }

    // 2. Fixed point #1: bottom-up interprocedural live_in[u]
    let mut live_in = vec![0u8; n];
    for (k, s) in sums.iter().enumerate() {
        live_in[k] = match s {
            Some(s) => s.local_rd_in,
            None => 0xff,
        };
    }
    let mut changed = true;
    while changed {
        changed = false;
        for (k, s) in sums.iter().enumerate() {
            let Some(s) = s else { continue };
            let mut li = live_in[k];
            for c in &s.xmm_calls {
                let cal_li = idx_of.get(&c.target).map_or(0xff, |&tk| live_in[tk]);
                li |= c.pass_before & cal_li;
            }
            if li != live_in[k] {
                live_in[k] = li;
                changed = true;
            }
        }
    }

    // Precompute per-caller union of live_in of all its callees (0xff if caller has any indirect/ext call)
    let mut caller_callee_li = vec![0u8; n];
    for (k, s) in sums.iter().enumerate() {
        let Some(s) = s else {
            caller_callee_li[k] = 0xff;
            continue;
        };
        let mut u = if s.has_indirect_or_ext { 0xffu8 } else { 0u8 };
        if u != 0xff {
            for c in &s.xmm_calls {
                u |= idx_of.get(&c.target).map_or(0xff, |&tk| live_in[tk]);
            }
        }
        caller_callee_li[k] = u;
    }

    // 3. Fixed point #2: top-down interprocedural live_out[v]
    changed = true;
    while changed {
        changed = false;
        for (k, s) in sums.iter().enumerate() {
            let Some(s) = s else { continue };
            let u_lo = live_out[k];
            let u_cli = caller_callee_li[k];
            for c in &s.xmm_calls {
                let Some(&tk) = idx_of.get(&c.target) else { continue };
                let need = if c.is_tail {
                    u_lo
                } else {
                    c.rd_after | (c.pass_after & u_lo) | (c.later_call_pass & u_cli)
                };
                if (live_out[tk] | need) != live_out[tk] {
                    live_out[tk] |= need;
                    changed = true;
                }
            }
        }
    }

    let mut map = FxHashMap::with_capacity_and_hasher(n, Default::default());
    for (k, &e) in entries.iter().enumerate() {
        if live_out[k] != 0xff {
            map.insert(e, live_out[k]);
        }
    }
    map
}

fn compute_eax_sets(cfg: &ModCfg, entries: &[u32], sums: &[Option<SseSummary>]) -> (FxHashSet<u32>, FxHashSet<u32>) {
    let mut no_read: FxHashSet<u32> = FxHashSet::default();
    for (&e, s) in entries.iter().zip(sums.iter()) {
        if let Some(s) = s {
            if !s.eax_local_read && !cfg.c_only.contains(&e) {
                no_read.insert(e);
            }
        }
    }
    loop {
        let mut removed = Vec::new();
        for (&e, s) in entries.iter().zip(sums.iter()) {
            if !no_read.contains(&e) {
                continue;
            }
            if let Some(s) = s {
                if s.eax_pre_kill_calls.iter().any(|t| !no_read.contains(t) && !cfg.intr.contains_key(t)) {
                    removed.push(e);
                }
            }
        }
        if removed.is_empty() {
            break;
        }
        for e in removed {
            no_read.remove(&e);
        }
    }
    let mut kills: FxHashSet<u32> = FxHashSet::default();
    for (&e, s) in entries.iter().zip(sums.iter()) {
        if no_read.contains(&e) {
            if let Some(s) = s {
                if !s.eax_survives_ret {
                    kills.insert(e);
                }
            }
        }
    }
    (no_read, kills)
}

/// 2-phase barrier-synchronized parallel compile for `obj` mode:
/// Phase 1 (`analyze_fn`) -> whole-module `no_sse` + `xmm_live_out` propagation -> Phase 2 (`emit_body`).
pub fn par_compile_2phase(im: &Image, cfg: &ModCfg, entries: &[u32], jobs: usize, want_sig: bool) -> (Vec<FnOut>, usize) {
    let n = entries.len();
    if n == 0 {
        return (vec![], 0);
    }
    let nth = threads(jobs).min(n.max(1));
    let shared = SharedSigs::new(im);
    let sse_sums: Mutex<Vec<Option<SseSummary>>> = Mutex::new(vec![None; n]);
    let final_cfg: Mutex<Option<ModCfg>> = Mutex::new(None);
    let results: Mutex<Vec<Option<FnOut>>> = Mutex::new((0..n).map(|_| None).collect());
    let b1 = Barrier::new(nth);
    let b2 = Barrier::new(nth);
    std::thread::scope(|s| {
        for tid in 0..nth {
            let shared = Arc::clone(&shared);
            let cfg_init = cfg.clone();
            let b1 = &b1;
            let b2 = &b2;
            let sse_sums = &sse_sums;
            let final_cfg = &final_cfg;
            let results = &results;
            s.spawn_scoped_big(move || {
                let mut cx = Cx::with_shared(im, cfg_init, shared);
                let mut my_fcs: Vec<(usize, Result<FnCompiler, (Vec<String>, usize)>)> = Vec::with_capacity(n / nth + 2);
                let mut my_sse: Vec<(usize, SseSummary)> = Vec::with_capacity(n / nth + 2);
                let mut j = tid;
                while j < n {
                    let e = entries[j];
                    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| analyze_fn(&mut cx, e)));
                    match r {
                        Ok(Ok(fc)) => {
                            my_sse.push((j, fc.sse_summary()));
                            my_fcs.push((j, Ok(fc)));
                        }
                        Ok(Err((Unsup(v), ni_cnt))) => {
                            my_fcs.push((j, Err((v, ni_cnt))));
                        }
                        Err(p) => {
                            let msg = p
                                .downcast_ref::<&str>()
                                .map(|s| s.to_string())
                                .or_else(|| p.downcast_ref::<String>().cloned())
                                .unwrap_or_default();
                            my_fcs.push((j, Err((vec![format!("emitter-error:panic:{}", &msg[..msg.len().min(60)])], 0))));
                        }
                    }
                    j += nth;
                }
                if !my_sse.is_empty() {
                    let mut sm = sse_sums.lock().unwrap();
                    for (idx, sum) in my_sse {
                        sm[idx] = Some(sum);
                    }
                }
                b1.wait();
                if tid == 0 {
                    let mut c = cx.m.clone();
                    let sm = sse_sums.lock().unwrap();
                    c.no_sse = Arc::new(compute_no_sse(entries, &sm));
                    c.xmm_live_out = Arc::new(compute_xmm_live_out(im, &c, entries, &sm));
                    let (eax_nr, eax_k) = compute_eax_sets(&c, entries, &sm);
                    c.eax_no_read = Arc::new(eax_nr);
                    c.eax_kills = Arc::new(eax_k);
                    *final_cfg.lock().unwrap() = Some(c);
                }
                b2.wait();
                cx.m = final_cfg.lock().unwrap().as_ref().unwrap().clone();
                let mut my_outs: Vec<(usize, FnOut)> = Vec::with_capacity(my_fcs.len());
                for (idx, item) in my_fcs {
                    let e = entries[idx];
                    let mut out = FnOut {
                        e,
                        ok: Ok(()),
                        approx: false,
                        ninsn: 0,
                        body: vec![],
                        rel: vec![],
                        rel_base: 0,
                        sig: (0, 0),
                        sig_unknown: false,
                        abi: Abi::Full,
                        flags_in: 0,
                        foreign: vec![],
                        hints: vec![],
                        irreducible: false,
                        inlined: 0,
                        var: vec![],
                        var_asked: 0,
                    };
                    let mut foreign = false;
                    let mut calls: Vec<u32> = vec![];
                    match item {
                        Ok(mut fc) => {
                            foreign = fc.foreign;
                            if cx.m.obj && !cx.lf.im.live.is_empty() {
                                calls = fc.call_sites();
                            }
                            let er = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| fc.emit_body(&mut cx, Abi::Full)));
                            match er {
                                Ok(Ok(body)) => {
                                    if let Some(forms) = &cfg.forms {
                                        forms.lock().unwrap().record(&fc);
                                    }
                                    out.approx = fc.approx;
                                    out.ninsn = fc.ninsn;
                                    out.body = body;
                                    out.rel = fc.c.rel.clone().unwrap_or_default();
                                    out.rel_base = fc.rel_base;
                                    out.sig = fc.sig;
                                    out.abi = fc.abi;
                                    out.flags_in = fc.flags_in;
                                    out.foreign = fc.foreign_targets.iter().copied().collect();
                                    out.hints = fc.hints;
                                    out.irreducible = fc.irreducible;
                                    out.inlined = fc.inlined;
                                }
                                Ok(Err(Unsup(v))) => {
                                    out.ok = Err(v);
                                    out.ninsn = fc.ninsn;
                                }
                                Err(p) => {
                                    let msg = p
                                        .downcast_ref::<&str>()
                                        .map(|s| s.to_string())
                                        .or_else(|| p.downcast_ref::<String>().cloned())
                                        .unwrap_or_default();
                                    out.ok = Err(vec![format!("emitter-error:panic:{}", &msg[..msg.len().min(60)])]);
                                }
                            }
                        }
                        Err((v, ni_cnt)) => {
                            out.ok = Err(v);
                            out.ninsn = ni_cnt;
                            if cx.m.obj && !cx.lf.im.live.is_empty() {
                                let mut b = FnCompiler::new(&cx, e, false);
                                if std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| b.build(&mut cx))).is_ok_and(|r| r.is_ok()) {
                                    calls = b.call_sites();
                                }
                            }
                        }
                    }
                    let roots = resume_roots(&cx.lf.im.live, out.ok.is_ok(), &calls);
                    if roots.is_empty() {
                    } else if out.ok.is_ok() {
                        let mut v = FnCompiler::new(&cx, e, foreign);
                        v.resume = roots;
                        out.var_asked = v.resume.len() as u32;
                        let vr = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                            v.analyze(&mut cx)?;
                            v.emit_body(&mut cx, Abi::Resume)
                        }));
                        if let Ok(Ok(body)) = vr {
                            let rel = v.c.rel.clone().unwrap_or_default();
                            out.var.push(VarOut { e, nout: v.sig.1, body, rel, rel_base: v.rel_base, hints: v.hints, roots: v.resume, nin: v.resume_nin });
                        }
                    } else {
                        // Runs as C (c_only, or an instruction x2w lacks): each live return site gets its own fragment,
                        // lifted from that site on, as long as the code after it lifts.
                        out.var_asked = roots.len() as u32;
                        for &r in &roots {
                            out.var.extend(compile_var(&mut cx, r, vec![r]));
                        }
                    }
                    if want_sig && out.ok.is_err() {
                        let s = cx.x87sig(e);
                        out.sig_unknown = s.is_none();
                        out.sig = s.unwrap_or((0, 0));
                    }
                    my_outs.push((idx, out));
                }
                let mut res = results.lock().unwrap();
                for (idx, o) in my_outs {
                    res[idx] = Some(o);
                }
            });
        }
    });
    let no_sse_len = final_cfg.into_inner().unwrap().map_or(0, |c| c.no_sse.len());
    (results.into_inner().unwrap().into_iter().map(|x| x.unwrap()).collect(), no_sse_len)
}

/// Phase 2: whole-module slim Multi-Value direct-call ABI selection (4x2/5x2/9x2/4x4/5x4).
pub fn select_slim_abis(
    im: &Image,
    entries: &[u32],
    summaries: &[Option<AbiSummary>],
    extra_addr_taken: &[u32],
    export_checks_cd: bool,
    pure_only: bool,
) -> FxHashMap<u32, Abi> {
    let mut abi_map: FxHashMap<u32, Abi> = entries.iter().map(|&e| (e, Abi::Full)).collect();
    let mut idx_of: FxHashMap<u32, usize> = FxHashMap::with_capacity_and_hasher(entries.len(), Default::default());
    for (k, &e) in entries.iter().enumerate() {
        idx_of.insert(e, k);
    }
    let n = entries.len();
    let mut ok_mask = vec![false; n];
    let mut tail_targets: FxHashSet<u32> = FxHashSet::default();
    let mut direct_callers: Vec<Vec<(usize, u32)>> = vec![vec![]; n];
    for (k, s) in summaries.iter().enumerate() {
        if let Some(s) = s {
            if s.ok {
                ok_mask[k] = true;
                for &t in &s.direct_tail_targets {
                    tail_targets.insert(t);
                }
                for &(t, call_a) in &s.direct_call_sites {
                    if let Some(&ti) = idx_of.get(&t) {
                        direct_callers[ti].push((k, call_a));
                    }
                }
            }
        }
    }
    // Propagate zero_cs and clobbers_cd to fixed point over direct calls
    let mut zero_cs = vec![false; n];
    let mut clobbers_cd = vec![true; n];
    for (k, s) in summaries.iter().enumerate() {
        if let Some(s) = s {
            if s.ok {
                zero_cs[k] = s.zero_cs_local
                    && !s.has_non_direct_call
                    && s.direct_tail_targets.is_empty()
                    && s.direct_callees.iter().all(|t| idx_of.get(t).map(|&ti| ok_mask[ti]).unwrap_or(false));
                clobbers_cd[k] = (s.gpr_writes & ((1 << 1) | (1 << 2))) != 0;
            }
        }
    }
    let mut changed = true;
    while changed {
        changed = false;
        for k in 0..n {
            if zero_cs[k] {
                if let Some(s) = &summaries[k] {
                    if s.direct_callees.iter().any(|t| !idx_of.get(t).map(|&ti| zero_cs[ti]).unwrap_or(false)) {
                        zero_cs[k] = false;
                        changed = true;
                    }
                }
            }
        }
    }
    changed = true;
    while changed {
        changed = false;
        for k in 0..n {
            if ok_mask[k] && !clobbers_cd[k] {
                if let Some(s) = &summaries[k] {
                    if s.direct_callees.iter().any(|t| idx_of.get(t).map(|&ti| clobbers_cd[ti]).unwrap_or(true)) {
                        clobbers_cd[k] = true;
                        changed = true;
                    }
                }
            }
        }
    }
    let mut extra_at: FxHashSet<u32> = extra_addr_taken.iter().copied().collect();
    // A callback address may be an unaligned immediate (e.g. push 1081bee0h),
    // absent from the aligned data scan. Only full-ABI entries are in the table.
    // Keep this separate from Image::ata, also used for switch discovery.
    for bytes in im.img.windows(4) {
        let v = u32::from_le_bytes(bytes.try_into().unwrap());
        if im.t0 <= v && v < im.t1 && idx_of.contains_key(&v) {
            extra_at.insert(v);
        }
    }
    for (k, &e) in entries.iter().enumerate() {
        if !ok_mask[k] || im.is_addr_taken(e) || extra_at.contains(&e) || tail_targets.contains(&e) {
            continue;
        }
        let s = summaries[k].as_ref().unwrap();
        let callers_cd_dead = !export_checks_cd
            && direct_callers[k].iter().all(|&(ck, ca)| {
                let live = summaries[ck].as_ref().and_then(|cs| cs.live_after_call.get(&ca).copied()).unwrap_or(0xff);
                (live & ((1 << 1) | (1 << 2))) == 0
            });
        if zero_cs[k] {
            let pure_ret = !s.has_store && s.ret_esp_ok && !s.has_call_or_tail;
            if pure_only && !pure_ret {
                continue;
            }
            if !clobbers_cd[k] || callers_cd_dead {
                abi_map.insert(e, if pure_ret { Abi::A4x2 } else { Abi::A5x2 });
            } else {
                abi_map.insert(e, if pure_ret { Abi::A4x4 } else { Abi::A5x4 });
            }
        } else if !pure_only && s.saved_cs_local {
            if !clobbers_cd[k] && export_checks_cd {
                abi_map.insert(e, Abi::A9x2);
            } else if callers_cd_dead {
                abi_map.insert(e, Abi::A5x2);
            }
        }
    }
    abi_map
}

trait BigSpawn<'scope> {
    fn spawn_scoped_big<F: FnOnce() + Send + 'scope>(&'scope self, f: F);
}
impl<'scope, 'env> BigSpawn<'scope> for std::thread::Scope<'scope, 'env> {
    fn spawn_scoped_big<F: FnOnce() + Send + 'scope>(&'scope self, f: F) {
        std::thread::Builder::new().stack_size(512 << 20).spawn_scoped(self, f).expect("spawn");
    }
}

pub fn sec(out: &mut Vec<u8>, id: u8, payload: &[u8]) {
    out.push(id);
    uleb(out, payload.len() as u64);
    out.extend_from_slice(payload);
}

fn functype(params: &[u8], results: &[u8]) -> Vec<u8> {
    let mut v = vec![0x60];
    uleb(&mut v, params.len() as u64);
    v.extend_from_slice(params);
    uleb(&mut v, results.len() as u64);
    v.extend_from_slice(results);
    v
}

pub fn hash_bits(n: usize) -> u32 {
    let x = (2 * n) as u64;
    let bl = 64 - x.leading_zeros();
    bl.max(4)
}

pub fn hash_bits_4x(n: usize) -> u32 {
    let x = (4 * n.max(1)) as u64;
    let bl = 64 - x.leading_zeros();
    bl.max(5)
}

pub fn hslot(e: u32, bits: u32) -> u32 {
    (e.wrapping_mul(2654435761)) >> (32 - bits)
}

pub struct Built {
    pub wasm: Vec<u8>,
    pub code_section: usize,
    pub outs: Vec<FnOut>,
    pub abi_counts: FxHashMap<&'static str, usize>,
    pub le500: usize,
    pub snippets: Vec<u32>,
}

pub fn standalone_cfg(entries: &[u32], opts: TurboOpts) -> ModCfg {
    let ni = 1 + MATH.len() as u32;
    let mut cfg = ModCfg::census();
    cfg.f_miss = 0;
    cfg.f_math = [1, 2, 3, 4, 5, 6, 7];
    for (k, &e) in entries.iter().enumerate() {
        cfg.index.insert(e, ni + k as u32);
    }
    let n = entries.len() as u32;
    cfg.f_icall = ni + n;
    cfg.f_lookup = cfg.f_icall + 1;
    // f_miss_adapter = f_icall + 2
    cfg.f_nan32 = cfg.f_icall + 3;
    cfg.f_nan64 = cfg.f_icall + 4;
    cfg.f_fixps = cfg.f_icall + 5;
    cfg.f_fixpd = cfg.f_icall + 6;
    cfg.g_fs = 0;
    cfg.g_h = 1;
    cfg.g_fcw = 2;
    cfg.g_mx = 3;
    cfg.g_xb = 4;
    cfg.g_st0 = 5;
    cfg.g_st1 = 6;
    cfg.g_miss_va = 7;
    cfg.t_unwind = 0;
    cfg.st_globals = true;
    cfg.observe = opts.observe;
    cfg.use_eh = opts.use_eh;
    cfg.persite_icall = opts.persite_icall;
    cfg.slim_abi = opts.slim_abi;
    cfg.branch_hints = opts.branch_hints;
    cfg.superopt = opts.superopt;
    cfg.fast_nan = opts.fast_nan;
    if let Some(b) = opts.base_override {
        cfg.g = b;
    }
    cfg
}

pub fn build_standalone(im: &Image, entries: &[u32], bench: bool, jobs: usize, opts: TurboOpts) -> Built {
    let mut cfg = standalone_cfg(entries, opts);
    let ni = 1 + MATH.len() as u32;
    let n = entries.len();
    let nth = threads(jobs).min(n.max(1));
    opts.add_inlining(im, &mut cfg, entries, nth);
    let shared = SharedSigs::new(im);

    // Single-pass barrier-synchronized Phase 1 (analyze) -> Phase 2 (slim ABI + no_sse + ht_bits) -> Phase 4 (emit)
    let summaries: Mutex<Vec<Option<AbiSummary>>> = Mutex::new(vec![None; n]);
    let sse_sums: Mutex<Vec<Option<SseSummary>>> = Mutex::new(vec![None; n]);
    let final_cfg: Mutex<Option<ModCfg>> = Mutex::new(None);
    let table_entries_slot: Mutex<Vec<u32>> = Mutex::new(vec![]);
    let results: Mutex<Vec<Option<FnOut>>> = Mutex::new((0..n).map(|_| None).collect());
    let b1 = Barrier::new(nth);
    let b2 = Barrier::new(nth);

    std::thread::scope(|s| {
        for tid in 0..nth {
            let shared = Arc::clone(&shared);
            let cfg_init = cfg.clone();
            let b1 = &b1;
            let b2 = &b2;
            let summaries = &summaries;
            let sse_sums = &sse_sums;
            let final_cfg = &final_cfg;
            let table_entries_slot = &table_entries_slot;
            let results = &results;
            s.spawn_scoped_big(move || {
                let mut cx = Cx::with_shared(im, cfg_init, shared);
                let mut my_fcs: Vec<(usize, Result<FnCompiler, (Vec<String>, usize)>)> = Vec::with_capacity(n / nth + 2);
                let mut my_sums: Vec<(usize, AbiSummary)> = vec![];
                let mut my_sse: Vec<(usize, SseSummary)> = Vec::with_capacity(n / nth + 2);
                let mut j = tid;
                while j < n {
                    let e = entries[j];
                    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| analyze_fn(&mut cx, e)));
                    match r {
                        Ok(Ok(fc)) => {
                            if opts.slim_abi {
                                my_sums.push((j, fc.abi_summary()));
                            }
                            my_sse.push((j, fc.sse_summary()));
                            my_fcs.push((j, Ok(fc)));
                        }
                        Ok(Err((Unsup(v), ni_cnt))) => {
                            my_fcs.push((j, Err((v, ni_cnt))));
                        }
                        Err(p) => {
                            let msg = p
                                .downcast_ref::<&str>()
                                .map(|s| s.to_string())
                                .or_else(|| p.downcast_ref::<String>().cloned())
                                .unwrap_or_default();
                            my_fcs.push((j, Err((vec![format!("emitter-error:panic:{}", &msg[..msg.len().min(60)])], 0))));
                        }
                    }
                    j += nth;
                }
                if !my_sums.is_empty() {
                    let mut sm = summaries.lock().unwrap();
                    for (idx, sum) in my_sums {
                        sm[idx] = Some(sum);
                    }
                }
                if !my_sse.is_empty() {
                    let mut sm = sse_sums.lock().unwrap();
                    for (idx, sum) in my_sse {
                        sm[idx] = Some(sum);
                    }
                }
                b1.wait();
                if tid == 0 {
                    let mut c = cx.m.clone();
                    if opts.slim_abi {
                        let sm = summaries.lock().unwrap();
                        // intrinsic bodies are emitted with the full ABI
                        let mut extra: Vec<u32> = c.intr.keys().copied().collect();
                        if bench {
                            extra.push(0xe7ebf0);
                        }
                        c.abi = select_slim_abis(im, entries, &sm, &extra, !bench, false);
                    }
                    {
                        let ssm = sse_sums.lock().unwrap();
                        c.no_sse = Arc::new(compute_no_sse(entries, &ssm));
                    }
                    let te: Vec<u32> = entries
                        .iter()
                        .copied()
                        .filter(|e| c.abi.get(e).copied().unwrap_or(Abi::Full) == Abi::Full)
                        .collect();
                    c.ht_bits = hash_bits_4x(te.len());
                    *table_entries_slot.lock().unwrap() = te;
                    *final_cfg.lock().unwrap() = Some(c);
                }
                b2.wait();
                let c = final_cfg.lock().unwrap().as_ref().unwrap().clone();
                cx.m = c;
                let mut my_outs: Vec<(usize, FnOut)> = Vec::with_capacity(my_fcs.len());
                for (idx, item) in my_fcs {
                    let e = entries[idx];
                    let mut out = FnOut {
                        e,
                        ok: Ok(()),
                        approx: false,
                        ninsn: 0,
                        body: vec![],
                        rel: vec![],
                        rel_base: 0,
                        sig: (0, 0),
                        sig_unknown: false,
                        abi: Abi::Full,
                        flags_in: 0,
                        foreign: vec![],
                        hints: vec![],
                        irreducible: false,
                        inlined: 0,
                        var: vec![],
                        var_asked: 0,
                    };
                    match item {
                        Ok(mut fc) => {
                            let abi = cx.m.abi.get(&e).copied().unwrap_or(Abi::Full);
                            let er = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| fc.emit_body(&mut cx, abi)));
                            match er {
                                Ok(Ok(body)) => {
                                    out.approx = fc.approx;
                                    out.ninsn = fc.ninsn;
                                    out.body = body;
                                    out.rel = fc.c.rel.clone().unwrap_or_default();
                                    out.rel_base = fc.rel_base;
                                    out.sig = fc.sig;
                                    out.abi = fc.abi;
                                    out.flags_in = fc.flags_in;
                                    out.foreign = fc.foreign_targets.iter().copied().collect();
                                    out.hints = fc.hints;
                                    out.irreducible = fc.irreducible;
                                    out.inlined = fc.inlined;
                                }
                                Ok(Err(Unsup(v))) => {
                                    out.ok = Err(v);
                                    out.ninsn = fc.ninsn;
                                }
                                Err(p) => {
                                    let msg = p
                                        .downcast_ref::<&str>()
                                        .map(|s| s.to_string())
                                        .or_else(|| p.downcast_ref::<String>().cloned())
                                        .unwrap_or_default();
                                    out.ok = Err(vec![format!("emitter-error:panic:{}", &msg[..msg.len().min(60)])]);
                                }
                            }
                        }
                        Err((v, ni_cnt)) => {
                            out.ok = Err(v);
                            out.ninsn = ni_cnt;
                        }
                    }
                    my_outs.push((idx, out));
                }
                let mut res = results.lock().unwrap();
                for (idx, o) in my_outs {
                    res[idx] = Some(o);
                }
            });
        }
    });

    cfg = final_cfg.into_inner().unwrap().unwrap();
    let table_entries = table_entries_slot.into_inner().unwrap();
    let outs: Vec<FnOut> = results.into_inner().unwrap().into_iter().map(|x| x.unwrap()).collect();

    let stub = {
        let mut s = ul(0);
        s.extend_from_slice(&[UNREACHABLE, END]);
        let mut v = ul(s.len() as u64);
        v.extend(s);
        v
    };
    let mut bodies: Vec<Vec<u8>> = Vec::with_capacity(n + 16);
    let mut all_hints: Vec<(u32, Vec<(usize, u8)>)> = vec![];
    let mut abi_counts: FxHashMap<&'static str, usize> = FxHashMap::default();
    let mut le500 = 0usize;
    for (k, o) in outs.iter().enumerate() {
        if o.ok.is_ok() {
            if o.body.len() <= 500 {
                le500 += 1;
            }
            *abi_counts.entry(o.abi.name()).or_insert(0) += 1;
            if !o.hints.is_empty() {
                all_hints.push((ni + k as u32, o.hints.clone()));
            }
            bodies.push(o.body.clone());
        } else {
            bodies.push(stub.clone());
        }
    }

    // Hash table over table_entries (4x sized for 1-probe hit rate)
    let bits = cfg.ht_bits;
    let size = 1usize << bits;
    let mut ht = vec![0u8; 8 * size];
    for h in 0..size {
        ht[8 * h..8 * h + 4].copy_from_slice(&HT_EMPTY.to_le_bytes());
    }
    for (slot_idx, &e) in table_entries.iter().enumerate() {
        let mut h = hslot(e, bits) as usize;
        while u32::from_le_bytes(ht[8 * h..8 * h + 4].try_into().unwrap()) != HT_EMPTY {
            h = (h + 1) & (size - 1);
        }
        ht[8 * h..8 * h + 4].copy_from_slice(&e.to_le_bytes());
        ht[8 * h + 4..8 * h + 8].copy_from_slice(&(slot_idx as u32).to_le_bytes());
    }
    let n_miss_slot = table_entries.len() as u32;
    let f_miss_adapter = cfg.f_icall + 2;

    // F_ICALL (9xi32) -> (9xi32): target=0, eax..edi=1..8; locals 9, 10, 11
    let mut ic = Code::new(cfg.g);
    ic.get(0);
    ic.i32(2654435761);
    ic.op(MUL);
    ic.i32(32 - bits as i64);
    ic.op(SHR_U);
    ic.set(9);
    ic.ops(&[LOOP, 0x40]);
    ic.get(9);
    ic.i32(3);
    ic.op(SHL);
    ic.tee(10);
    ic.load(32, Some(cfg.standalone_ht()), false);
    ic.tee(11);
    ic.i32(HT_EMPTY as i32 as i64);
    ic.op(EQ);
    ic.hint(0);
    ic.ops(&[IF, 0x40]);
    for r in 0..9 {
        ic.get(r);
    }
    ic.call(cfg.f_miss, false);
    ic.ops(&[UNREACHABLE, END]);
    ic.get(11);
    ic.get(0);
    ic.ops(&[EQ, IF, 0x40]);
    for r in 1..9 {
        ic.get(r);
    }
    ic.get(10);
    ic.load(32, Some(cfg.standalone_ht() + 4), false);
    ic.call_ind(0, 0, true);
    ic.op(END);
    ic.get(9);
    ic.i32(1);
    ic.op(ADD);
    ic.i32(size as i64 - 1);
    ic.op(AND);
    ic.set(9);
    ic.br(0, false);
    ic.ops(&[END, UNREACHABLE, END]);
    let mut ic_locs = ul(1);
    uleb(&mut ic_locs, 3);
    ic_locs.push(I32);
    if !ic.hints.is_empty() {
        all_hints.push((cfg.f_icall, ic.hints.iter().map(|&(o, v)| (ic_locs.len() + o, v)).collect()));
    }
    let mut ic_body = ic_locs;
    ic_body.extend_from_slice(&ic.b);
    let mut icf = ul(ic_body.len() as u64);
    icf.extend(ic_body);
    bodies.push(icf);

    // F_LOOKUP (i32 target) -> (i32 table_slot)
    let mut lk = Code::new(cfg.g);
    lk.get(0);
    lk.i32(2654435761);
    lk.op(MUL);
    lk.i32(32 - bits as i64);
    lk.op(SHR_U);
    lk.set(1);
    lk.ops(&[LOOP, 0x40]);
    lk.get(1);
    lk.i32(3);
    lk.op(SHL);
    lk.tee(2);
    lk.load(32, Some(cfg.standalone_ht()), false);
    lk.tee(3);
    lk.i32(HT_EMPTY as i32 as i64);
    lk.op(EQ);
    lk.hint(0);
    lk.ops(&[IF, 0x40]);
    lk.get(0);
    lk.gset(cfg.g_miss_va);
    lk.i32(n_miss_slot as i64);
    lk.ops(&[RETURN, END]);
    lk.get(3);
    lk.get(0);
    lk.ops(&[EQ, IF, 0x40]);
    lk.get(2);
    lk.load(32, Some(cfg.standalone_ht() + 4), false);
    lk.ops(&[RETURN, END]);
    lk.get(1);
    lk.i32(1);
    lk.op(ADD);
    lk.i32(size as i64 - 1);
    lk.op(AND);
    lk.set(1);
    lk.br(0, false);
    lk.ops(&[END, UNREACHABLE, END]);
    let mut lk_locs = ul(1);
    uleb(&mut lk_locs, 3);
    lk_locs.push(I32);
    if !lk.hints.is_empty() {
        all_hints.push((cfg.f_lookup, lk.hints.iter().map(|&(o, v)| (lk_locs.len() + o, v)).collect()));
    }
    let mut lk_body = lk_locs;
    lk_body.extend_from_slice(&lk.b);
    let mut lkf = ul(lk_body.len() as u64);
    lkf.extend(lk_body);
    bodies.push(lkf);

    // F_MISS_ADAPTER (8xi32) -> (9xi32)
    let mut ma = Code::new(cfg.g);
    ma.gget(cfg.g_miss_va);
    for r in 0..8 {
        ma.get(r);
    }
    ma.call(cfg.f_miss, false);
    ma.ops(&[UNREACHABLE, END]);
    let mut ma_body = ul(0);
    ma_body.extend_from_slice(&ma.b);
    let mut maf = ul(ma_body.len() as u64);
    maf.extend(ma_body);
    bodies.push(maf);

    // SSE NaN/fixup helpers
    for (b, _, _) in crate::sse::helpers(cfg.f_nan32, false, cfg.g) {
        bodies.push(b);
    }

    let mut fsig: Vec<u32> = entries
        .iter()
        .map(|e| cfg.abi.get(e).copied().unwrap_or(Abi::Full).type_idx())
        .collect();
    fsig.extend_from_slice(&[1, 9, 0, 6, 7, 8, 8]);

    let mut exports: Vec<Vec<u8>> = entries
        .iter()
        .map(|&e| {
            let mut v = name(&format!("f_{:x}", e));
            v.push(0);
            uleb(&mut v, cfg.index[&e] as u64);
            v
        })
        .collect();

    if opts.use_eh {
        let f_eh_throw = ni + fsig.len() as u32;
        let f_eh_call = f_eh_throw + 1;
        let mut et = Code::new(cfg.g);
        for r in 0..9 {
            et.get(r);
        }
        et.throw(cfg.t_unwind);
        et.op(END);
        let mut et_body = ul(0);
        et_body.extend_from_slice(&et.b);
        let mut etf = ul(et_body.len() as u64);
        etf.extend(et_body);
        bodies.push(etf);

        let mut ec = Code::new(cfg.g);
        ec.op(BLOCK);
        sleb(&mut ec.b, 10);
        ec.op(TRY_TABLE);
        sleb(&mut ec.b, 10);
        uleb(&mut ec.b, 1);
        ec.op(0x00);
        uleb(&mut ec.b, cfg.t_unwind as u64);
        uleb(&mut ec.b, 0);
        for r in 0..9 {
            ec.get(r);
        }
        ec.call(cfg.f_icall, false);
        ec.ops(&[END, END, END]);
        let mut ec_body = ul(0);
        ec_body.extend_from_slice(&ec.b);
        let mut ecf = ul(ec_body.len() as u64);
        ecf.extend(ec_body);
        bodies.push(ecf);

        fsig.extend_from_slice(&[2, 1]);
        let mut ex_tag = name("unwind");
        ex_tag.push(4);
        uleb(&mut ex_tag, cfg.t_unwind as u64);
        exports.push(ex_tag);
        let mut ex_th = name("eh_throw");
        ex_th.push(0);
        uleb(&mut ex_th, f_eh_throw as u64);
        exports.push(ex_th);
        let mut ex_cl = name("eh_call");
        ex_cl.push(0);
        uleb(&mut ex_cl, f_eh_call as u64);
        exports.push(ex_cl);
    }

    if bench {
        for (nm, code) in bench_drivers(&cfg) {
            bodies.push(code);
            fsig.push(3);
            let mut v = name(nm);
            v.push(0);
            uleb(&mut v, (ni - 1 + fsig.len() as u32) as u64);
            exports.push(v);
        }
    }

    for (nm, g) in [("h", cfg.g_h), ("mx", cfg.g_mx), ("fcw", cfg.g_fcw), ("st0", cfg.g_st0), ("st1", cfg.g_st1)] {
        let mut v = name(nm);
        v.push(3);
        uleb(&mut v, g as u64);
        exports.push(v);
    }

    let r9 = [I32; 9];
    let r2 = [I32; 2];
    let r4 = [I32; 4];
    let types = vec![
        functype(&[I32; 8], &r9),              // 0: ABI_FULL
        functype(&[I32; 9], &r9),              // 1: F_ICALL / F_EH_CALL
        functype(&[I32; 9], &[]),              // 2: env.miss / T_UNWIND / F_EH_THROW
        functype(&[I32], &[]),                 // 3: bench driver
        functype(&[F64], &[F64]),              // 4: math1
        functype(&[F64, F64], &[F64]),         // 5: math2
        functype(&[I32, I32], &[I32]),         // 6: nan32
        functype(&[I64, I64], &[I64]),         // 7: nan64
        functype(&[V128, V128, V128], &[V128]), // 8: fixps/fixpd
        functype(&[I32], &[I32]),              // 9: F_LOOKUP
        functype(&[], &r9),                    // 10: try_table block type
        functype(&[I32; 4], &r2),              // 11: ABI_4X2
        functype(&[I32; 5], &r2),              // 12: ABI_5X2
        functype(&[I32; 4], &r4),              // 13: ABI_4X4
        functype(&[I32; 5], &r4),              // 14: ABI_5X4
        functype(&[I32; 9], &r2),              // 15: ABI_9X2
    ];

    let mut imports = vec![];
    {
        let mut v = name("env");
        v.extend(name("miss"));
        v.push(0);
        uleb(&mut v, 2);
        imports.push(v);
    }
    for m in MATH {
        let mut v = name("env");
        v.extend(name(m));
        v.push(0);
        uleb(&mut v, if m == "atan2" || m == "fmod" { 5 } else { 4 });
        imports.push(v);
    }
    {
        let mut v = name("env");
        v.extend(name("mem"));
        v.extend_from_slice(&[2, 1]);
        uleb(&mut v, 65535);
        uleb(&mut v, 65535);
        imports.push(v);
        let mut v = name("env");
        v.extend(name("fs"));
        v.extend_from_slice(&[3, I32, 0]);
        imports.push(v);
    }

    let mut table_fidxs: Vec<u32> = table_entries.iter().map(|e| cfg.index[e]).collect();
    table_fidxs.push(f_miss_adapter);

    let mut out = b"\x00asm\x01\x00\x00\x00".to_vec();
    sec(&mut out, 1, &vecb(&types));
    sec(&mut out, 2, &vecb(&imports));
    sec(&mut out, 3, &vecb(&fsig.iter().map(|&t| ul(t as u64)).collect::<Vec<_>>()));
    {
        let mut t = vec![0x70, 0x00];
        uleb(&mut t, table_fidxs.len() as u64);
        sec(&mut out, 4, &vecb(&[t]));
    }
    if opts.use_eh {
        let mut tg = vec![0x00];
        uleb(&mut tg, 2);
        sec(&mut out, 13, &vecb(&[tg]));
    }
    let gl_i32 = |v: i64| -> Vec<u8> {
        let mut g = vec![I32, 1, 0x41];
        sleb(&mut g, v);
        g.push(0x0b);
        g
    };
    let gl_f64_zero = || -> Vec<u8> {
        let mut g = vec![F64, 1, 0x44];
        g.extend_from_slice(&0.0f64.to_le_bytes());
        g.push(0x0b);
        g
    };
    sec(
        &mut out,
        6,
        &vecb(&[
            gl_i32(0x811c9dc5i64 - (1i64 << 32)),
            gl_i32(0x27f),
            gl_i32(0x1f80),
            gl_i32(XB as i64),
            gl_f64_zero(),
            gl_f64_zero(),
            gl_i32(0),
        ]),
    );
    sec(&mut out, 7, &vecb(&exports));
    {
        let mut el = vec![0x00, 0x41, 0x00, 0x0b];
        el.extend(vecb(&table_fidxs.iter().map(|&fi| ul(fi as u64)).collect::<Vec<_>>()));
        sec(&mut out, 9, &vecb(&[el]));
    }
    if opts.branch_hints && !all_hints.is_empty() {
        all_hints.sort_by_key(|x| x.0);
        let bh_entries: Vec<Vec<u8>> = all_hints
            .iter()
            .map(|(fidx, hlist)| {
                let mut v = ul(*fidx as u64);
                let items: Vec<Vec<u8>> = hlist
                    .iter()
                    .map(|&(off, val)| {
                        let mut e = ul(off as u64);
                        uleb(&mut e, 1);
                        e.push(val);
                        e
                    })
                    .collect();
                v.extend(vecb(&items));
                v
            })
            .collect();
        let mut payload = name("metadata.code.branch_hint");
        payload.extend(vecb(&bh_entries));
        sec(&mut out, 0, &payload);
    }
    let code_section = vecb(&bodies);
    let code_len = code_section.len();
    sec(&mut out, 10, &code_section);
    {
        let mut d = vec![0x00, 0x41];
        sleb(&mut d, cfg.standalone_ht() as i32 as i64);
        d.push(0x0b);
        uleb(&mut d, ht.len() as u64);
        d.extend_from_slice(&ht);
        sec(&mut out, 11, &vecb(&[d]));
    }
    let mut snippets: Vec<u32> = cfg.snippets.keys().copied().collect();
    snippets.sort_unstable();
    Built { wasm: out, code_section: code_len, outs, abi_counts, le500, snippets }
}

// ---- CRT bench drivers (same workloads and FNV checksum as tools/wasm_budget/codegen/bench.c) -------------------

const K: u32 = 8;
const R0: u32 = 2;
const T: u32 = 11;

struct D<'a> {
    c: Code,
    m: &'a ModCfg,
}

impl<'a> D<'a> {
    fn mix(&mut self, push: &dyn Fn(&mut Code)) {
        for b in 0..4 {
            self.c.gget(self.m.g_h);
            push(&mut self.c);
            if b > 0 {
                self.c.i32(8 * b);
                self.c.op(SHR_U);
            }
            self.c.i32(0xff);
            self.c.ops(&[AND, XOR]);
            self.c.i32(16777619);
            self.c.op(MUL);
            self.c.gset(self.m.g_h);
        }
    }
    fn call(&mut self, f: u32, args: &[&dyn Fn(&mut Code)]) {
        let stk: i64 = (96 << 20) - 0x1000;
        let sp = stk - 4 * (args.len() as i64 + 1);
        let c = &mut self.c;
        c.i32(sp);
        c.i32(0xdead0000);
        c.stg(32);
        for (j, a) in args.iter().enumerate() {
            c.i32(sp + 4 + 4 * j as i64);
            a(c);
            c.stg(32);
        }
        c.i32(sp);
        c.set(R0 + 4);
        let abi = self.m.abi.get(&f).copied().unwrap_or(Abi::Full);
        match abi {
            Abi::A4x2 | Abi::A4x4 => {
                for r in [0, 1, 2, 4] {
                    c.get(R0 + r);
                }
                c.call(self.m.index[&f], false);
                if abi == Abi::A4x2 {
                    c.set(R0 + 4);
                    c.set(R0);
                } else {
                    c.set(R0 + 4);
                    c.set(R0 + 2);
                    c.set(R0 + 1);
                    c.set(R0);
                }
            }
            Abi::A5x2 | Abi::A5x4 => {
                for r in [0, 1, 2, 4] {
                    c.get(R0 + r);
                }
                c.i32(0xdead0000);
                c.call(self.m.index[&f], false);
                if abi == Abi::A5x2 {
                    c.set(R0 + 4);
                    c.set(R0);
                } else {
                    c.set(R0 + 4);
                    c.set(R0 + 2);
                    c.set(R0 + 1);
                    c.set(R0);
                }
            }
            Abi::A9x2 => {
                for r in 0..8 {
                    c.get(R0 + r);
                }
                c.i32(0xdead0000);
                c.call(self.m.index[&f], false);
                c.set(R0 + 4);
                c.set(R0);
            }
            Abi::Full | Abi::Resume => {
                for r in 0..8 {
                    c.get(R0 + r);
                }
                c.call(self.m.index[&f], false);
                for r in (0..8).rev() {
                    c.set(R0 + r);
                }
                c.i32(0xdead0000);
                c.ops(&[NE, IF, 0x40, UNREACHABLE, END]);
            }
        }
    }
    fn loop_(&mut self, n_expr: &dyn Fn(&mut Code), body: &mut dyn FnMut(&mut D)) {
        self.c.i32(0);
        self.c.set(1);
        self.c.ops(&[BLOCK, 0x40, LOOP, 0x40]);
        self.c.get(1);
        n_expr(&mut self.c);
        self.c.op(GE_S);
        self.c.br(1, true);
        body(self);
        self.c.get(1);
        self.c.i32(1);
        self.c.op(ADD);
        self.c.set(1);
        self.c.br(0, false);
        self.c.ops(&[END, END]);
    }
    fn finish(mut self) -> Vec<u8> {
        self.c.op(END);
        let mut body = ul(1);
        uleb(&mut body, (K + 3) as u64);
        body.push(I32);
        body.extend_from_slice(&self.c.b);
        let mut v = ul(body.len() as u64);
        v.extend(body);
        v
    }
}

fn k_and(m: i64, base: i64) -> impl Fn(&mut Code) {
    move |c: &mut Code| {
        c.i32(base);
        c.get(1);
        c.i32(m);
        c.ops(&[AND, ADD]);
    }
}

fn it_div(n: i64) -> impl Fn(&mut Code) {
    move |c: &mut Code| {
        c.get(0);
        if n != 1 {
            c.i32(n);
            c.op(DIV_S);
        }
    }
}

pub fn bench_drivers(m: &ModCfg) -> Vec<(&'static str, Vec<u8>)> {
    let (s, d, q, qt, nq) = (0x3000000i64, 0x3800000i64, 0x4000000i64, 0x4100000i64, 256i64);
    let g = m.g as i64;
    let mut out = vec![];
    let new = || D { c: Code::new(m.g), m };
    // strlen
    let mut x = new();
    x.loop_(&it_div(1), &mut |x| {
        x.call(0xe7e9c0, &[&k_and(3, s)]);
        x.mix(&|c| c.get(R0));
    });
    out.push(("strlen", x.finish()));
    // memcpy_small
    let mut x = new();
    x.loop_(
        &|c| {
            c.get(0);
            c.i32(20);
            c.op(MUL);
        },
        &mut |x| {
            x.call(0xe73200, &[&k_and(7, d), &k_and(15, s), &|c| {
                c.get(1);
                c.i32(63);
                c.op(REM_S);
                c.i32(1);
                c.op(ADD);
            }]);
            x.mix(&|c| c.get(R0));
        },
    );
    out.push(("memcpy_small", x.finish()));
    // memcpy_4k
    let mut x = new();
    x.loop_(&it_div(4), &mut |x| {
        x.call(0xe73200, &[&k_and(3, d), &k_and(1, s), &k_and(31, 4096)]);
        x.mix(&|c| {
            c.get(1);
            c.i32(4000);
            c.op(REM_S);
            c.i32(d + 100);
            c.op(ADD);
            c.ld(8);
        });
    });
    out.push(("memcpy_4k", x.finish()));
    // memset_4k
    let mut x = new();
    x.loop_(&it_div(4), &mut |x| {
        x.call(0xe72ba0, &[&k_and(3, d), &|c| {
            c.get(1);
            c.i32(26);
            c.op(REM_S);
            c.i32(65);
            c.op(ADD);
        }, &k_and(31, 4096)]);
        x.mix(&|c| {
            c.get(1);
            c.i32(4000);
            c.op(REM_S);
            c.i32(d + 1);
            c.op(ADD);
            c.ld(8);
        });
    });
    out.push(("memset_4k", x.finish()));
    // qsort
    let mut x = new();
    x.loop_(
        &|c| {
            c.get(0);
            c.i32(200);
            c.op(DIV_S);
            c.i32(1);
            c.op(ADD);
        },
        &mut |x| {
            x.c.i32(g + q);
            x.c.i32(g + qt);
            x.c.i32(16 * nq);
            x.c.ops(&[0xfc, 0x0a, 0x00, 0x00]);
            x.call(0xe77a90, &[&|c| c.i32(q), &|c| c.i32(nq), &|c| c.i32(16), &|c| c.i32(0xe7ebf0)]);
            x.c.i32(0);
            x.c.set(T);
            x.c.ops(&[BLOCK, 0x40, LOOP, 0x40]);
            x.mix(&|c| {
                c.get(T);
                c.i32(q);
                c.op(ADD);
                c.ld(32);
            });
            x.c.get(T);
            x.c.i32(4);
            x.c.op(ADD);
            x.c.tee(T);
            x.c.i32(16 * nq);
            x.c.op(LT_U);
            x.c.br(0, true);
            x.c.ops(&[END, END]);
        },
    );
    out.push(("qsort", x.finish()));
    out
}

// ---- JSON helpers -----------------------------------------------------------------------------------------------

pub fn jstr(s: &str) -> String {
    let mut o = String::from("\"");
    for ch in s.chars() {
        match ch {
            '"' => o.push_str("\\\""),
            '\\' => o.push_str("\\\\"),
            c if (c as u32) < 0x20 => o.push_str(&format!("\\u{:04x}", c as u32)),
            c => o.push(c),
        }
    }
    o.push('"');
    o
}

pub fn jlist(v: &[String]) -> String {
    format!("[{}]", v.iter().map(|s| jstr(s)).collect::<Vec<_>>().join(", "))
}

pub fn status_counts(outs: &[FnOut]) -> FxHashMap<String, usize> {
    let mut m = FxHashMap::default();
    for o in outs {
        if let Err(v) = &o.ok {
            for s in v {
                *m.entry(s.clone()).or_insert(0) += 1;
            }
        }
    }
    m
}
