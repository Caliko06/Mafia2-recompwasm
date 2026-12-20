//! Relocatable wasm object (.o) under the host Ctx ABI, linkable by wasm-ld with C (P1-TURBO 8x9 + x87 globals).
use crate::fc::*;
use crate::front::Image;
use crate::module::*;
use crate::wasm::*;
use crate::x87::MATH;
use rustc_hash::{FxHashMap, FxHashSet};
use std::collections::BTreeMap;

// Ctx field offsets on wasm32 (host/rt.h); x2w/hybrid_rt.c _Static_asserts the same numbers.
const OFF_R: u32 = 0;
const OFF_RET: u32 = 40;
const OFF_FS: u32 = 56;
const OFF_FCW: u32 = 92;
const OFF_FTOP: u32 = 100;
const OFF_FTAG: u32 = 104;
const OFF_ST: u32 = 112;
const OFF_XMM: u32 = 256;
const G_FS: u32 = 0;
const G_H: u32 = 1;
const G_FCW: u32 = 2;
const G_MX: u32 = 3;
const G_XB: u32 = 4;
const G_CTX: u32 = 5;
const G_ST0: u32 = 6;
const G_ST1: u32 = 7;
const LATE: u32 = 1 << 30;
const R_FUNC: u8 = 0;
const R_TABLE_I32: u8 = 2;
const R_MEM_LEB: u8 = 3;
const R_MEM_I32: u8 = 5;
const R_TYPE: u8 = 6;
const R_TABLE_NUM: u8 = 20;
/// `--hot-tab FILE`: entry VAs that keep a slot in the function table (and so a probe in every x2w_icall hash table).
/// Every other lifted function is reached through x2w_cold by a numeric id (see Obj::cold_dispatch), so a worker's wasm
/// instance carries a few thousand table entries instead of ~132k (V8: ~28 bytes per entry per instance). None: all hot.
pub static HOT_TAB: std::sync::OnceLock<FxHashSet<u32>> = std::sync::OnceLock::new();
/// Table index values at or above this are cold ids, never table slots.
pub const COLD_BASE: u32 = 0x8000_0000;
const LOAD32: u8 = 0x28;
const STORE32: u8 = 0x36;
const F64LOAD: u8 = 0x2b;
const F64STORE: u8 = 0x39;

fn ld(c: &mut Code, off: u32, op: u8, align: u8) {
    c.op(op);
    c.op(align);
    c.uleb(off as u64);
}

#[allow(dead_code)]
pub struct ObjStats {
    pub functions: usize,
    pub ok: usize,
    pub insns_ok: usize,
    pub insns_all: usize,
    pub object_bytes: usize,
    pub code_bytes: usize,
    pub fallbacks: Vec<u32>,
    pub inlined_sites: u64,
    pub snippets: usize,
    pub intrinsics: usize,
    pub no_sse_fns: usize,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SharedRole {
    /// Standalone single-image object: local globals, local .bss.x2w_ht, local helpers.
    Local,
    /// Multi-image batch owner (image 0, mafia2.exe): exports shared globals, unified .bss.x2w_ht, and helpers.
    Owner,
    /// Multi-image batch member (DLLs): imports shared globals, unified x2w_ht, and helpers from Owner.
    Import,
}

pub struct Obj {
    entries: Vec<u32>,
    cfuncs: Vec<u32>,
    imports: Vec<(String, u32)>,
    nbase: usize,
    ni0: u32,
    cimp: FxHashMap<u32, u32>,
    f_dyn: u32,
    shared: SharedRole,
    pub(crate) cfg: ModCfg,
    pub opts: TurboOpts,
}

/// One image's block of the `x2w_tabs` segment, which host/dispatch.c walks from __start_x2w_tabs to __stop_x2w_tabs:
/// u32 ht (address of x2w_icall's table: .bss, host/dispatch.c sets every key to HT_EMPTY before filling it), u32 ht_bits, u32 ngroups, then per group
/// u32 enter (0: already a C function), u32 count, count x (u32 entry VA, u32 table index of x2w_<e>).
#[derive(Default)]
struct Tab {
    b: Vec<u8>,
    rel: Vec<Rel>,
}

impl Tab {
    fn word(&mut self, v: u32) {
        self.b.extend_from_slice(&v.to_le_bytes());
    }
    fn reloc(&mut self, rtype: u8, space: Space, k: u32) {
        self.rel.push(Rel { off: self.b.len(), rtype, space, k, addend: 0 });
        self.word(0);
    }
}

struct F {
    ty: u32,
    body: Vec<u8>,
    rel: Vec<Rel>,
    sym: String,
    flags: u32,
}

impl Obj {
    pub fn new(entries: &[u32], cfuncs: &[u32], base: u32) -> Obj {
        Self::new_with_role(entries, cfuncs, base, SharedRole::Local, 0)
    }

    pub fn new_with_role(entries: &[u32], cfuncs: &[u32], base: u32, shared: SharedRole, unified_ht_bits: u32) -> Obj {
        let es: FxHashSet<u32> = entries.iter().copied().collect();
        let cfuncs: Vec<u32> = cfuncs.iter().copied().filter(|t| !es.contains(t)).collect();
        let mut imports: Vec<(String, u32)> = vec![("rn_call".into(), 2)];
        for m in MATH {
            imports.push((
                if m == "exp2m1" { "x2w_exp2m1".into() } else { m.into() },
                if m == "atan2" || m == "fmod" { 5 } else { 4 },
            ));
        }
        let f_retslow = imports.len() as u32;
        imports.push(("rn_ret_slow".into(), 2));
        let f_mxget = imports.len() as u32;
        imports.push(("x2w_mxcsr_get".into(), 9));
        let f_mxset = imports.len() as u32;
        imports.push(("x2w_mxcsr_set".into(), 10));
        let mut sh_icall = 0u32;
        let mut sh_nan32 = 0u32;
        let mut sh_nan64 = 0u32;
        let mut sh_fixps = 0u32;
        let mut sh_fixpd = 0u32;
        let mut sh_dyn = 0u32;
        if shared == SharedRole::Import {
            sh_icall = imports.len() as u32;
            imports.push(("x2w_icall".into(), 1));
            sh_nan32 = imports.len() as u32;
            imports.push(("x2w_nan32".into(), 6));
            sh_nan64 = imports.len() as u32;
            imports.push(("x2w_nan64".into(), 7));
            sh_fixps = imports.len() as u32;
            imports.push(("x2w_fixps".into(), 8));
            sh_fixpd = imports.len() as u32;
            imports.push(("x2w_fixpd".into(), 8));
            sh_dyn = imports.len() as u32;
            imports.push(("x2w_dyn".into(), 1));
        }
        let nbase = imports.len();
        let mut cimp: FxHashMap<u32, u32> = FxHashMap::default();
        for &t in &cfuncs {
            cimp.insert(t, imports.len() as u32);
            imports.push((format!("f_{:x}", t), 3));
        }
        let ni = imports.len() as u32;
        let mut cfg = ModCfg::census();
        cfg.obj = true;
        cfg.st_globals = true;
        cfg.ht_bits = if unified_ht_bits > 0 { unified_ht_bits } else { hash_bits_4x(entries.len()) };
        cfg.persite_icall = true;
        cfg.g = base;
        cfg.f_miss = 0;
        cfg.f_math = [1, 2, 3, 4, 5, 6, 7];
        cfg.f_retslow = f_retslow;
        cfg.f_mxget = f_mxget;
        cfg.f_mxset = f_mxset;
        let n = entries.len() as u32;
        for (k, &e) in entries.iter().enumerate() {
            cfg.index.insert(e, ni + k as u32);
        }
        let f_dyn = if shared == SharedRole::Import {
            cfg.f_icall = sh_icall;
            cfg.f_nan32 = sh_nan32;
            cfg.f_nan64 = sh_nan64;
            cfg.f_fixps = sh_fixps;
            cfg.f_fixpd = sh_fixpd;
            for (k, &t) in cfuncs.iter().enumerate() {
                cfg.thunk.insert(t, ni + n + k as u32);
            }
            sh_dyn
        } else {
            cfg.f_icall = ni + n;
            cfg.f_nan32 = ni + n + 1;
            cfg.f_nan64 = ni + n + 2;
            cfg.f_fixps = ni + n + 3;
            cfg.f_fixpd = ni + n + 4;
            let f_dyn = ni + n + 5;
            for (k, &t) in cfuncs.iter().enumerate() {
                cfg.thunk.insert(t, f_dyn + 1 + k as u32);
            }
            f_dyn
        };
        cfg.g_fs = G_FS;
        cfg.g_h = G_H;
        cfg.g_fcw = G_FCW;
        cfg.g_mx = G_MX;
        cfg.g_xb = G_XB;
        cfg.g_ctx = G_CTX;
        cfg.g_st0 = G_ST0;
        cfg.g_st1 = G_ST1;
        Obj { entries: entries.to_vec(), cfuncs, imports, nbase, ni0: ni, cimp, f_dyn, shared, cfg, opts: TurboOpts::default() }
    }

    pub fn set_exclusions(&mut self, c_only: FxHashSet<u32>, mid_hooks: FxHashSet<u32>, check_spin: bool) {
        self.cfg.c_only = c_only;
        self.cfg.mid_hooks = mid_hooks;
        self.cfg.check_spin = check_spin;
    }

    pub fn set_persite_icall(&mut self, enabled: bool) {
        self.cfg.persite_icall = enabled;
        if self.shared == SharedRole::Local {
            self.cfg.ht_bits = if enabled { hash_bits_4x(self.entries.len()) } else { hash_bits(self.entries.len()) };
        }
    }

    fn finish(c: Code, locs: &[u8]) -> (Vec<u8>, Vec<Rel>) {
        let mut body = Vec::with_capacity(locs.len() + c.b.len());
        body.extend_from_slice(locs);
        body.extend_from_slice(&c.b);
        let pre = ul(body.len() as u64);
        let base = pre.len() + locs.len();
        let rel = c.rel.unwrap_or_default().into_iter().map(|r| Rel { off: base + r.off, ..r }).collect();
        let mut out = Vec::with_capacity(pre.len() + body.len());
        out.extend_from_slice(&pre);
        out.extend_from_slice(&body);
        (out, rel)
    }

    fn rc(&self) -> Code {
        let mut c = Code::new(self.cfg.g);
        c.rel = Some(vec![]);
        c
    }

    /// (target, eax..edi) -> (ret, eax..edi): hash lookup -> return_call_indirect; miss -> x2w_dyn
    fn icall(&self, ht_size: usize, bits: u32) -> (Vec<u8>, Vec<Rel>) {
        let mut ic = self.rc();
        // Fast bypass for host APIs / D3D9 COM methods (>= HOST_BASE = 0xe0000000): never in guest ht.
        ic.get(0);
        ic.i32(0xe000_0000u32 as i32 as i64);
        ic.ops(&[GE_U, IF, 0x40]);
        for r in 0..9 {
            ic.get(r);
        }
        ic.call(self.f_dyn, true);
        ic.op(END);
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
        let rl = |ic: &mut Code, rtype: u8, space: Space, k: u32, addend: i64| {
            let off = ic.b.len();
            ic.rel.as_mut().unwrap().push(Rel { off, rtype, space, k, addend });
            ic.b.extend_from_slice(&pad5(0));
        };
        ic.ops(&[LOAD32, 2]);
        rl(&mut ic, R_MEM_LEB, Space::D, 0, 0);
        ic.tee(11);
        ic.i32(crate::fc::HT_EMPTY as i32 as i64);
        ic.ops(&[EQ, IF, 0x40]);
        for r in 0..9 {
            ic.get(r);
        }
        ic.call(self.f_dyn, true);
        ic.op(END);
        ic.get(11);
        ic.get(0);
        ic.ops(&[EQ, IF, 0x40]);
        for r in 1..9 {
            ic.get(r);
        }
        ic.get(10);
        ic.ops(&[LOAD32, 2]);
        rl(&mut ic, R_MEM_LEB, Space::D, 0, 4);
        ic.op(RET_CALL_IND);
        rl(&mut ic, R_TYPE, Space::Ty, 0, 0);
        rl(&mut ic, R_TABLE_NUM, Space::TT, 0, 0);
        ic.op(END);
        ic.get(9);
        ic.i32(1);
        ic.op(ADD);
        ic.i32(ht_size as i64 - 1);
        ic.op(AND);
        ic.set(9);
        ic.br(0, false);
        ic.ops(&[END, UNREACHABLE, END]);
        let mut locs = ul(1);
        uleb(&mut locs, 3);
        locs.push(I32);
        Self::finish(ic, &locs)
    }

    /// x2w_cold(r0..r7, id): the lifted function with cold id `id`, by tail call (type 1 in, the callee's type 0 out).
    /// Two levels so V8 compiles only the shards that cold calls reach: shard k is a br_table over 256 ids.
    /// Returns the index of x2w_cold in the final function numbering.
    fn cold_dispatch(&self, funcs: &mut Vec<F>, cold: &[u32]) -> u32 {
        const SHARD: usize = 256;
        let mut shard_fn: Vec<u32> = vec![];
        for part in cold.chunks(SHARD) {
            let mut c = self.rc();
            let n = part.len();
            for _ in 0..=n {
                c.ops(&[BLOCK, 0x40]);
            }
            c.get(8);
            c.i32(255);
            c.op(AND);
            c.op(BR_TABLE);
            uleb(&mut c.b, n as u64);
            for i in 0..n {
                uleb(&mut c.b, i as u64);
            }
            uleb(&mut c.b, n as u64);
            c.op(END);
            for &e in part {
                for r in 0..8 {
                    c.get(r);
                }
                c.call(self.cfg.index[&e], true);
                c.op(END);
            }
            c.ops(&[UNREACHABLE, END]);
            let (b, r) = Self::finish(c, &ul(0));
            shard_fn.push(self.ni0 + funcs.len() as u32);
            funcs.push(F { ty: 1, body: b, rel: r, sym: format!("x2w_cold_{}", shard_fn.len() - 1), flags: 2 });
        }
        let mut c = self.rc();
        let n = shard_fn.len();
        for _ in 0..=n {
            c.ops(&[BLOCK, 0x40]);
        }
        c.get(8);
        c.i32(8);
        c.op(SHR_U);
        c.op(BR_TABLE);
        uleb(&mut c.b, n as u64);
        for i in 0..n {
            uleb(&mut c.b, i as u64);
        }
        uleb(&mut c.b, n as u64);
        c.op(END);
        for &f in &shard_fn {
            for r in 0..9 {
                c.get(r);
            }
            c.call(f, true);
            c.op(END);
        }
        c.ops(&[UNREACHABLE, END]);
        let (b, r) = Self::finish(c, &ul(0));
        let k = self.ni0 + funcs.len() as u32;
        funcs.push(F { ty: 1, body: b, rel: r, sym: "x2w_cold".into(), flags: 2 });
        k
    }

    fn fpush(c: &mut Code, ctx: u32, value: &dyn Fn(&mut Code)) {
        c.get(ctx);
        c.get(ctx);
        ld(c, OFF_FTOP, LOAD32, 2);
        c.i32(1);
        c.op(SUB);
        c.i32(7);
        c.op(AND);
        ld(c, OFF_FTOP, STORE32, 2);
        c.get(ctx);
        c.get(ctx);
        ld(c, OFF_FTOP, LOAD32, 2);
        c.i32(3);
        c.op(SHL);
        c.op(ADD);
        value(c);
        ld(c, OFF_ST, F64STORE, 3);
        c.get(ctx);
        c.get(ctx);
        ld(c, OFF_FTAG, LOAD32, 2);
        c.i32(1);
        c.get(ctx);
        ld(c, OFF_FTOP, LOAD32, 2);
        c.ops(&[SHL, OR]);
        ld(c, OFF_FTAG, STORE32, 2);
    }

    fn fpop(c: &mut Code, ctx: u32) {
        c.get(ctx);
        c.get(ctx);
        ld(c, OFF_FTOP, LOAD32, 2);
        c.i32(3);
        c.op(SHL);
        c.op(ADD);
        ld(c, OFF_ST, F64LOAD, 3);
        c.get(ctx);
        c.get(ctx);
        ld(c, OFF_FTAG, LOAD32, 2);
        c.i32(1);
        c.get(ctx);
        ld(c, OFF_FTOP, LOAD32, 2);
        c.op(SHL);
        c.i32(-1);
        c.ops(&[XOR, AND]);
        ld(c, OFF_FTAG, STORE32, 2);
        c.get(ctx);
        c.get(ctx);
        ld(c, OFF_FTOP, LOAD32, 2);
        c.i32(1);
        c.op(ADD);
        c.i32(7);
        c.op(AND);
        ld(c, OFF_FTOP, STORE32, 2);
    }

    /// direct -> C (8x9 + G_ST0/G_ST1). imp_key None: dynamic (param 0 = target, through rn_call); else C f_<t>
    fn thunk(&self, imp_key: Option<u32>, sig: Option<(i32, i32)>) -> (Vec<u8>, Vec<Rel>) {
        let mut c = self.rc();
        let p = if imp_key.is_none() { 1 } else { 0 };
        let (ctx, top) = (p + 8, p + 9);
        c.gget(G_CTX);
        c.set(ctx);
        for r in 0..8 {
            c.get(ctx);
            c.get(p + r);
            ld(&mut c, OFF_R + 4 * r, STORE32, 2);
        }
        c.get(ctx);
        c.gget(G_FCW);
        ld(&mut c, OFF_FCW, STORE32, 2);
        let nin = sig.map(|s| s.0).unwrap_or(0);
        for k in (0..nin).rev() {
            let g = if k == 0 { G_ST0 } else { G_ST1 };
            Self::fpush(&mut c, ctx, &|c: &mut Code| {
                c.gget(g);
                c.op(0xbf); // f64.reinterpret_i64
            });
        }
        if sig.is_none() {
            c.get(ctx);
            ld(&mut c, OFF_FTOP, LOAD32, 2);
            c.set(top);
        }
        match imp_key {
            None => {
                c.get(ctx);
                c.get(0);
                c.call(0, false);
            }
            Some(k) => {
                c.get(ctx);
                c.call(k, false);
            }
        }
        if !matches!(sig, Some((_, 0))) {
            if sig.is_none() {
                c.get(ctx);
                ld(&mut c, OFF_FTOP, LOAD32, 2);
                c.get(top);
                c.i32(nin as i64);
                c.op(ADD);
                c.i32(7);
                c.op(AND);
                c.ops(&[NE, IF, 0x40]);
            }
            Self::fpop(&mut c, ctx);
            c.op(0xbd); // i64.reinterpret_f64
            c.gset(G_ST0);
            if sig.is_none() {
                c.op(END);
            }
        }
        c.get(ctx);
        ld(&mut c, OFF_FCW, LOAD32, 2);
        c.gset(G_FCW);
        c.get(ctx);
        ld(&mut c, OFF_RET, LOAD32, 2);
        for r in 0..8 {
            c.get(ctx);
            ld(&mut c, OFF_R + 4 * r, LOAD32, 2);
        }
        c.op(END);
        let mut locs = ul(1);
        uleb(&mut locs, if sig.is_none() { 2 } else { 1 });
        locs.push(I32);
        Self::finish(c, &locs)
    }

    /// C ABI entry into a direct function of x87 signature `sig` (zero FP overhead when sig == (0,0)):
    /// Some(e): f_<e>(Ctx*), what C code links to by name (wasm-ld drops the ones nothing references).
    /// None: x2w_enter(Ctx*, i32 table index), the one entry host/dispatch.c uses for every x2w function of `sig`.
    /// resume: x2w_renter_<nin>_<nout>(Ctx*, i32 table index, i32 k), the entry of a resumable variant (x2w_v_<e>,
    /// type 1) at its return site k; nin is what that site's call returned on the x87 stack.
    fn entry(&self, e: Option<u32>, sig: (i32, i32), resume: bool, cold: Option<u32>) -> (Vec<u8>, Vec<Rel>) {
        let mut c = self.rc();
        let ctx = 0u32;
        let res = if resume { 3u32 } else if e.is_some() { 1u32 } else { 2u32 };
        let (nin, nout) = sig;
        c.get(ctx);
        c.gset(G_CTX);
        c.get(ctx);
        c.i32(OFF_XMM as i64);
        c.op(ADD);
        c.gset(G_XB);
        c.get(ctx);
        ld(&mut c, OFF_FS, LOAD32, 2);
        c.gset(G_FS);
        c.get(ctx);
        ld(&mut c, OFF_FCW, LOAD32, 2);
        c.gset(G_FCW);
        if nin > 0 {
            for k in 0..nin {
                Self::fpop(&mut c, ctx);
                c.op(0xbd); // i64.reinterpret_f64
                c.gset(if k == 0 { G_ST0 } else { G_ST1 });
            }
        }
        for r in 0..8 {
            c.get(ctx);
            ld(&mut c, OFF_R + 4 * r, LOAD32, 2);
        }
        match e {
            Some(e) => c.call(self.cfg.index[&e], false),
            None if resume => {
                c.get(2);
                c.get(1);
                c.call_ind(1, 0, false);
            }
            None => {
                c.get(1);
                match cold {
                    Some(f) => {
                        c.i32((COLD_BASE - 1) as i64); // the Tab value is COLD_BASE | id
                        c.op(AND);
                        c.call(f, false)
                    }
                    None => c.call_ind(0, 0, false),
                }
            }
        }
        for r in (0..9).rev() {
            c.set(res + r);
        }
        for r in 0..8 {
            c.get(ctx);
            c.get(res + 1 + r);
            ld(&mut c, OFF_R + 4 * r, STORE32, 2);
        }
        c.get(ctx);
        c.get(res);
        ld(&mut c, OFF_RET, STORE32, 2);
        if nout != 0 {
            Self::fpush(&mut c, ctx, &|c: &mut Code| {
                c.gget(G_ST0);
                c.op(0xbf); // f64.reinterpret_i64
            });
        }
        c.get(ctx);
        c.gget(G_FCW);
        ld(&mut c, OFF_FCW, STORE32, 2);
        c.op(END);
        let mut locs = ul(1);
        uleb(&mut locs, 9);
        locs.push(I32);
        Self::finish(c, &locs)
    }

    fn build_inner(&self, im: &Image, jobs: usize) -> (Vec<u8>, Vec<FnOut>, FxHashMap<u32, (i32, i32)>, usize, usize, usize, usize) {
        let nth = threads(jobs);
        let mut cfg = self.cfg.clone();
        cfg.superopt = self.opts.superopt;
        cfg.fast_nan = self.opts.fast_nan;
        cfg.c_only.extend(flag_producers(im, &cfg, &self.entries, nth));
        self.opts.add_inlining(im, &mut cfg, &self.entries, nth);
        let snippets_len = cfg.snippets.len();
        let intr_len = cfg.intr.len();
        let (outs, no_sse_len) = par_compile_2phase(im, &cfg, &self.entries, nth, true);
        let n = self.entries.len();
        let mut funcs: Vec<F> = Vec::with_capacity(2 * n + self.cfuncs.len() + 8);
        // (index in funcs, branch hints at offsets from the body's locals start): carried through wasm-ld in x2w.bh
        let mut fhints: Vec<(u32, Vec<(usize, u8)>)> = vec![];
        let mut late: Vec<(u32, String, u32)> = vec![];
        let mut sigs: FxHashMap<u32, (i32, i32)> = FxHashMap::with_capacity_and_hasher(n, Default::default());
        let mut ok_entries: Vec<u32> = Vec::with_capacity(n);
        for o in &outs {
            sigs.insert(o.e, o.sig);
            if o.ok.is_ok() {
                ok_entries.push(o.e);
                let rel = o.rel.iter().map(|r| Rel { off: o.rel_base + r.off, ..*r }).collect();
                if !o.hints.is_empty() {
                    fhints.push((funcs.len() as u32, o.hints.clone()));
                }
                funcs.push(F { ty: 0, body: o.body.clone(), rel, sym: format!("x2w_{:x}", o.e), flags: 2 });
            } else {
                let key = LATE + late.len() as u32;
                late.push((key, format!("f_{:x}", o.e), 3));
                let (b, r) = self.thunk(Some(key), (!o.sig_unknown).then_some(o.sig));
                funcs.push(F { ty: 0, body: b, rel: r, sym: format!("x2w_{:x}", o.e), flags: 2 });
            }
        }
        let bits = self.cfg.ht_bits;
        let ht_size = 1usize << bits;
        let helper_flags = if self.shared == SharedRole::Owner { 0 } else { 2 };
        if self.shared != SharedRole::Import {
            let (b, r) = self.icall(ht_size, bits);
            funcs.push(F { ty: 1, body: b, rel: r, sym: "x2w_icall".into(), flags: helper_flags });
            for (k, (b, rel, base)) in crate::sse::helpers(self.cfg.f_nan32, true, self.cfg.g).into_iter().enumerate() {
                let rel = rel.into_iter().map(|r| Rel { off: base + r.off, ..r }).collect();
                funcs.push(F {
                    ty: [6, 7, 8, 8][k],
                    body: b,
                    rel,
                    sym: ["x2w_nan32", "x2w_nan64", "x2w_fixps", "x2w_fixpd"][k].into(),
                    flags: helper_flags,
                });
            }
            let (b, r) = self.thunk(None, None);
            funcs.push(F { ty: 1, body: b, rel: r, sym: "x2w_dyn".into(), flags: helper_flags });
        }
        if !self.cfuncs.is_empty() {
            let mut cx = Cx::new(im, self.cfg.clone());
            for &t in &self.cfuncs {
                let sig = cx.x87sig(t);
                let (b, r) = self.thunk(Some(self.cimp[&t]), sig);
                funcs.push(F { ty: 0, body: b, rel: r, sym: format!("x2w_to_{:x}", t), flags: 2 });
            }
        }
        for &e in &ok_entries {
            let (b, r) = self.entry(Some(e), sigs[&e], false, None);
            funcs.push(F { ty: 3, body: b, rel: r, sym: format!("f_{:x}", e), flags: 0 });
        }
        // Dispatch table of this image (see Tab): ok entries grouped by x87 signature, one x2w_enter per group;
        // failed entries are C functions already (x2w_<e> is a thunk to f_<e>) and only feed x2w_icall's table.
        // With --hot-tab, a lifted function outside the hot set has no table slot: its Tab value is a cold id and its
        // group (cold = true) enters through x2w_cold. host/dispatch.c keeps cold ids out of every ht.
        let mut cold: Vec<u32> = vec![];
        let mut cold_id: FxHashMap<u32, u32> = FxHashMap::default();
        if let Some(hot) = HOT_TAB.get() {
            for &e in &ok_entries {
                if !hot.contains(&e) {
                    cold_id.insert(e, cold.len() as u32);
                    cold.push(e);
                }
            }
        }
        let f_cold = if cold.is_empty() { None } else { Some(self.cold_dispatch(&mut funcs, &cold)) };
        eprintln!("hot-tab: {} cold of {} lifted functions", cold.len(), ok_entries.len());
        let mut groups: BTreeMap<(Option<(i32, i32)>, bool), Vec<u32>> = BTreeMap::new();
        for o in &outs {
            groups.entry((o.ok.is_ok().then_some(o.sig), cold_id.contains_key(&o.e))).or_default().push(o.e);
        }
        let mut tab = Tab::default();
        tab.reloc(R_MEM_I32, Space::D, 0);
        tab.word(bits);
        tab.word(groups.len() as u32);
        for ((sig, is_cold), es) in &groups {
            match *sig {
                Some(sig) => {
                    let k = self.ni0 + funcs.len() as u32;
                    let (b, r) = self.entry(None, sig, false, is_cold.then(|| f_cold.unwrap()));
                    let tag = if *is_cold { "cold_" } else { "" };
                    funcs.push(F { ty: 2, body: b, rel: r, sym: format!("x2w_enter_{}{}_{}", tag, sig.0, sig.1), flags: 2 });
                    tab.reloc(R_TABLE_I32, Space::F, k);
                }
                None => tab.word(0),
            }
            tab.word(es.len() as u32);
            for &e in es {
                tab.word(e);
                match cold_id.get(&e) {
                    Some(&id) => tab.word(COLD_BASE | id),
                    None => tab.reloc(R_TABLE_I32, Space::F, self.cfg.index[&e]),
                }
            }
        }
        // Resumable variants (x2w_v_<e>) and the table host/dispatch.c resumes them from (x2w_rtabs): u32 ngroups, per
        // group u32 enter (x2w_renter_<nin>_<nout>), u32 nvar, per variant u32 table index, u32 k0, u32 n, n x u32
        // return site (site j resumes with k = k0 + j).
        let mut rgroups: BTreeMap<(i32, i32), Vec<(u32, u32, Vec<u32>)>> = BTreeMap::new();
        for v in outs.iter().flat_map(|o| o.var.iter()) {
            let k = self.ni0 + funcs.len() as u32;
            let rel = v.rel.iter().map(|r| Rel { off: v.rel_base + r.off, ..*r }).collect();
            if !v.hints.is_empty() {
                fhints.push((funcs.len() as u32, v.hints.clone()));
            }
            funcs.push(F { ty: 1, body: v.body.clone(), rel, sym: format!("x2w_v_{:x}", v.e), flags: 2 });
            // roots are sorted by nin (fc.rs resume_stubs): one run per nin, each with its x2w_renter_<nin>_<nout>
            let mut k0 = 0;
            while k0 < v.roots.len() {
                let nin = v.nin[k0];
                let k1 = k0 + v.nin[k0..].iter().take_while(|&&x| x == nin).count();
                rgroups.entry((nin as i32, v.nout)).or_default().push((k, k0 as u32, v.roots[k0..k1].to_vec()));
                k0 = k1;
            }
        }
        {
            let asked: u64 = outs.iter().map(|o| o.var_asked as u64).sum();
            let vs: Vec<&VarOut> = outs.iter().flat_map(|o| o.var.iter()).collect();
            let failed = outs.iter().filter(|o| o.var_asked > 0 && o.var.is_empty()).count();
            eprintln!(
                "resume: {} variants ({} failed), {} of {} return sites, {} code bytes",
                vs.len(),
                failed,
                vs.iter().map(|v| v.roots.len()).sum::<usize>(),
                asked,
                vs.iter().map(|v| v.body.len()).sum::<usize>()
            );
        }
        let mut rtab = Tab::default();
        rtab.word(rgroups.len() as u32);
        for (sig, vs) in &rgroups {
            let k = self.ni0 + funcs.len() as u32;
            let (b, r) = self.entry(None, *sig, true, None);
            funcs.push(F { ty: 11, body: b, rel: r, sym: format!("x2w_renter_{}_{}", sig.0, sig.1), flags: 2 });
            rtab.reloc(R_TABLE_I32, Space::F, k);
            rtab.word(vs.len() as u32);
            for (k, k0, rs) in vs {
                rtab.reloc(R_TABLE_I32, Space::F, *k);
                rtab.word(*k0);
                rtab.word(rs.len() as u32);
                for &r in rs {
                    rtab.word(r);
                }
            }
        }
        let code_bytes: usize = funcs.iter().map(|f| f.body.len()).sum();
        let data = self.emit(&funcs, &fhints, &late, &tab, &rtab, ht_size);
        (data, outs, sigs, code_bytes, snippets_len, intr_len, no_sse_len)
    }

    pub fn build_fast(&self, im: &Image, jobs: usize) -> (Vec<u8>, ObjStats) {
        let (data, outs, _, code_bytes, snippets, intrinsics, no_sse_fns) = self.build_inner(im, jobs);
        let ok = outs.iter().filter(|o| o.ok.is_ok()).count();
        let insns_ok: usize = outs.iter().filter(|o| o.ok.is_ok()).map(|o| o.ninsn).sum();
        let insns_all: usize = outs.iter().map(|o| o.ninsn).sum();
        let fallbacks: Vec<u32> = outs.iter().filter(|o| o.ok.is_err()).map(|o| o.e).collect();
        let inlined_sites: u64 = outs.iter().map(|o| o.inlined as u64).sum();
        let st = ObjStats {
            functions: self.entries.len(),
            ok,
            insns_ok,
            insns_all,
            object_bytes: data.len(),
            code_bytes,
            fallbacks,
            inlined_sites,
            snippets,
            intrinsics,
            no_sse_fns,
        };
        (data, st)
    }

    pub fn build(&self, im: &Image, jobs: usize) -> (Vec<u8>, String) {
        let nth = threads(jobs);
        let (data, outs, sigs, code_bytes, _, _, _) = self.build_inner(im, jobs);
        let n = self.entries.len();
        let ok: Vec<&FnOut> = outs.iter().filter(|o| o.ok.is_ok()).collect();
        let x87: Vec<String> = self
            .entries
            .iter()
            .filter(|e| sigs[e] != (0, 0))
            .map(|e| format!("\"{:x}\": [{}, {}]", e, sigs[e].0, sigs[e].1))
            .collect();
        let flags_in: Vec<String> = outs
            .iter()
            .filter(|o| o.ok.is_ok() && o.flags_in != 0)
            .map(|o| format!("\"{:x}\": {}", o.e, o.flags_in))
            .collect();
        let foreign: Vec<String> = outs
            .iter()
            .filter(|o| o.ok.is_ok() && !o.foreign.is_empty())
            .map(|o| {
                format!(
                    "\"{:x}\": [{}]",
                    o.e,
                    o.foreign.iter().map(|t| format!("\"{:x}\"", t)).collect::<Vec<_>>().join(", ")
                )
            })
            .collect();
        let uns: Vec<String> = outs
            .iter()
            .filter_map(|o| o.ok.as_ref().err().map(|v| format!("\"{:x}\": {}", o.e, jlist(v))))
            .collect();
        let rep = format!(
            "{{\"functions\": {}, \"ok\": {}, \"x86_insns_ok\": {}, \"object_bytes\": {}, \"code_bytes\": {}, \"emit_s\": \"EMIT_S\", \"lifter_init_s\": \"INIT_S\", \"threads\": {}, \"cfuncs\": [{}], \"x87sig\": {{{}}}, \"flags_in\": {{{}}}, \"foreign\": {{{}}}, \"unsupported\": {{{}}}}}",
            n,
            ok.len(),
            ok.iter().map(|o| o.ninsn).sum::<usize>(),
            data.len(),
            code_bytes,
            nth,
            self.cfuncs.iter().map(|t| format!("\"{:x}\"", t)).collect::<Vec<_>>().join(", "),
            x87.join(", "),
            flags_in.join(", "),
            foreign.join(", "),
            uns.join(", ")
        );
        (data, rep)
    }

    fn emit(&self, funcs: &[F], fhints: &[(u32, Vec<(usize, u8)>)], late: &[(u32, String, u32)], tab: &Tab, rtab: &Tab, ht_size: usize) -> Vec<u8> {
        let r9 = [I32; 9];
        let ft = |p: &[u8], r: &[u8]| -> Vec<u8> {
            let mut v = vec![0x60];
            uleb(&mut v, p.len() as u64);
            v.extend_from_slice(p);
            uleb(&mut v, r.len() as u64);
            v.extend_from_slice(r);
            v
        };
        let types = vec![
            ft(&[I32; 8], &r9),                     // 0: x2w_<e> / x2w_to_<t> (8x9)
            ft(&[I32; 9], &r9),                     // 1: x2w_icall / x2w_dyn (9x9)
            ft(&[I32, I32], &[]),                   // 2: rn_call / rn_ret_slow
            ft(&[I32], &[]),                        // 3: f_<va>(Ctx*)
            ft(&[F64], &[F64]),                     // 4: math1
            ft(&[F64, F64], &[F64]),                // 5: math2
            ft(&[I32, I32], &[I32]),                // 6: nan32
            ft(&[I64, I64], &[I64]),                // 7: nan64
            ft(&[V128, V128, V128], &[V128]),       // 8: fixps/fixpd
            ft(&[], &[I32]),                        // 9: x2w_mxcsr_get
            ft(&[I32], &[]),                        // 10: x2w_mxcsr_set
            ft(&[I32, I32, I32], &[]),              // 11: x2w_renter_<nin>_<nout>(Ctx*, table index, k)
        ];
        let total_code: usize = funcs.iter().map(|f| f.body.len()).sum();
        let total_rel: usize = funcs.iter().map(|f| f.rel.len()).sum();
        let mut code_rel: Vec<Rel> = Vec::with_capacity(total_rel);
        let mut payload = Vec::with_capacity(total_code + 8);
        uleb(&mut payload, funcs.len() as u64);
        let mut code_sorted = true;
        let mut prev_off = 0usize;
        for f in funcs {
            let off = payload.len();
            for r in &f.rel {
                let ro = off + r.off;
                if ro < prev_off {
                    code_sorted = false;
                }
                prev_off = ro;
                code_rel.push(Rel { off: ro, ..*r });
            }
            payload.extend_from_slice(&f.body);
        }
        // Data: Local/Owner have seg 0 = .bss.x2w_ht, seg 1 = x2w_tabs, seg 2 = x2w_rtabs; Import has seg 0 = x2w_tabs,
        // seg 1 = x2w_rtabs (imports x2w_ht).
        let ht_len = 8 * ht_size;
        let mut data = if self.shared == SharedRole::Import {
            let mut d = ul(2);
            d.extend_from_slice(&[0x00, 0x41, 0x00, 0x0b]);
            d
        } else {
            let mut d = ul(3);
            d.extend_from_slice(&[0x00, 0x41, 0x00, 0x0b]);
            uleb(&mut d, ht_len as u64);
            d.resize(d.len() + ht_len, 0);
            d.extend_from_slice(&[0x00, 0x41]);
            sleb(&mut d, ht_len as i64);
            d.push(0x0b);
            d
        };
        uleb(&mut data, tab.b.len() as u64);
        let tab_base = data.len();
        data.extend_from_slice(&tab.b);
        let mut data_rel: Vec<Rel> = tab.rel.iter().map(|r| Rel { off: tab_base + r.off, ..*r }).collect();
        let rtab_at = if self.shared == SharedRole::Import { tab.b.len() } else { ht_len + tab.b.len() };
        data.push(0x00);
        data.push(0x41);
        sleb(&mut data, rtab_at as i64);
        data.push(0x0b);
        uleb(&mut data, rtab.b.len() as u64);
        let rtab_base = data.len();
        data.extend_from_slice(&rtab.b);
        data_rel.extend(rtab.rel.iter().map(|r| Rel { off: rtab_base + r.off, ..*r }));
        let mut imp_map: FxHashMap<u32, (&str, u32)> = FxHashMap::default();
        let mut imp_keys: Vec<u32> = Vec::with_capacity(self.imports.len() + late.len());
        for (k, (nm, ty)) in self.imports.iter().enumerate() {
            imp_map.insert(k as u32, (nm.as_str(), *ty));
            imp_keys.push(k as u32);
        }
        for (k, nm, ty) in late {
            imp_map.insert(*k, (nm.as_str(), *ty));
            imp_keys.push(*k);
        }
        let mut used_imp: FxHashSet<u32> = FxHashSet::default();
        for r in code_rel.iter().chain(data_rel.iter()) {
            if r.space == Space::F && imp_map.contains_key(&r.k) {
                used_imp.insert(r.k);
            }
        }
        let keep: Vec<u32> = imp_keys
            .into_iter()
            .filter(|&k| (k as usize) < self.nbase || used_imp.contains(&k))
            .collect();
        let mut fidx: FxHashMap<u32, u32> = FxHashMap::with_capacity_and_hasher(keep.len() + funcs.len(), Default::default());
        for (idx, &k) in keep.iter().enumerate() {
            fidx.insert(k, idx as u32);
        }
        let ni = keep.len() as u32;
        for k in 0..funcs.len() {
            fidx.insert(self.ni0 + k as u32, ni + k as u32);
        }
        for r in &code_rel {
            if r.space == Space::F && r.rtype == R_FUNC {
                payload[r.off..r.off + 5].copy_from_slice(&pad5(fidx[&r.k]));
            }
        }
        let mut imports: Vec<Vec<u8>> = keep
            .iter()
            .map(|k| {
                let (nm, t) = imp_map[k];
                let mut v = name("env");
                v.extend(name(nm));
                v.push(0);
                uleb(&mut v, t as u64);
                v
            })
            .collect();
        let global_names = ["x2w_fs", "x2w_h", "x2w_fcw", "x2w_mxcsr", "x2w_xb", "x2w_ctx", "x2w_st0", "x2w_st1"];
        {
            let mut v = name("env");
            v.extend(name("__linear_memory"));
            v.extend_from_slice(&[2, 0, 0]);
            imports.push(v);
            let mut v = name("env");
            v.extend(name("__indirect_function_table"));
            v.extend_from_slice(&[1, 0x70, 0, 0]);
            imports.push(v);
            if self.shared == SharedRole::Import {
                for (k, nm) in global_names.iter().enumerate() {
                    let mut v = name("env");
                    v.extend(name(nm));
                    v.push(3); // global import
                    v.push(if k < 6 { I32 } else { I64 });
                    v.push(1); // mutable
                    imports.push(v);
                }
            }
        }
        let mut sections: Vec<Vec<u8>> = vec![];
        let push = |sections: &mut Vec<Vec<u8>>, id: u8, payload: Vec<u8>, nm: Option<&str>| {
            let mut p = Vec::with_capacity(payload.len() + 32);
            if let Some(nm) = nm {
                p.extend(name(nm));
            }
            p.extend(payload);
            let mut s = Vec::with_capacity(p.len() + 6);
            s.push(id);
            uleb(&mut s, p.len() as u64);
            s.extend(p);
            sections.push(s);
        };
        push(&mut sections, 1, vecb(&types), None);
        push(&mut sections, 2, vecb(&imports), None);
        {
            let mut fsec = Vec::with_capacity(funcs.len() + 8);
            uleb(&mut fsec, funcs.len() as u64);
            for f in funcs {
                uleb(&mut fsec, f.ty as u64);
            }
            push(&mut sections, 3, fsec, None);
        }
        if self.shared != SharedRole::Import {
            let mut gl: Vec<Vec<u8>> = [0i64, 0x811c9dc5, 0x27f, 0x1f80, crate::fc::XB as i64, 0]
                .iter()
                .map(|&v| {
                    let mut g = vec![I32, 1, 0x41];
                    sleb(&mut g, s32(v));
                    g.push(0x0b);
                    g
                })
                .collect();
            // G_ST0 / G_ST1 as i64 globals (i64.const 0) so Emscripten's webassembly.py parses global inits cleanly
            for _ in 0..2 {
                gl.push(vec![I64, 1, 0x42, 0x00, 0x0b]);
            }
            push(&mut sections, 6, vecb(&gl), None);
        }
        push(&mut sections, 10, payload, None);
        let code_idx = sections.len() - 1;
        push(&mut sections, 11, data, None);
        let data_idx = sections.len() - 1;
        // x2w.bh: 5-byte entries (u32 code-section offset of the hinted if/br_if, patched by wasm-ld through
        // R_WASM_FUNCTION_OFFSET_I32 = body start + addend; u8 hint). `x2w_rs fold` turns it into
        // metadata.code.branch_hint at the final instruction offsets (wasm-ld cannot place that section itself).
        let mut bh_rel: Vec<Rel> = vec![];
        let bh_idx = if fhints.is_empty() {
            None
        } else {
            let mut bh = Vec::with_capacity(fhints.iter().map(|h| 5 * h.1.len()).sum());
            for (k, hs) in fhints {
                for &(off, v) in hs {
                    bh_rel.push(Rel { off: bh.len(), rtype: 8, space: Space::F, k: self.ni0 + *k, addend: off as i64 });
                    bh.extend_from_slice(&[0, 0, 0, 0, v]);
                }
            }
            push(&mut sections, 0, bh, Some("x2w.bh"));
            Some(sections.len() - 1)
        };
        // symbols
        let nsyms = keep.len() + funcs.len() + 8 + 4;
        let mut sym_buf = Vec::with_capacity(nsyms * 16);
        uleb(&mut sym_buf, nsyms as u64);
        let mut fsym: FxHashMap<u32, u32> = FxHashMap::with_capacity_and_hasher(keep.len() + funcs.len(), Default::default());
        let mut sym_id = 0u32;
        for &k in &keep {
            fsym.insert(k, sym_id);
            sym_id += 1;
            sym_buf.push(0);
            uleb(&mut sym_buf, 0x10);
            uleb(&mut sym_buf, fidx[&k] as u64);
        }
        for (k, f) in funcs.iter().enumerate() {
            fsym.insert(self.ni0 + k as u32, sym_id);
            sym_id += 1;
            sym_buf.push(0);
            uleb(&mut sym_buf, f.flags as u64);
            uleb(&mut sym_buf, (ni + k as u32) as u64);
            uleb(&mut sym_buf, f.sym.len() as u64);
            sym_buf.extend_from_slice(f.sym.as_bytes());
        }
        let mut gsym: [u32; 8] = [0; 8];
        for (k, nm) in global_names.iter().enumerate() {
            gsym[k] = sym_id;
            sym_id += 1;
            sym_buf.push(2);
            match self.shared {
                SharedRole::Import => {
                    uleb(&mut sym_buf, 0x10); // WASM_SYM_UNDEFINED: name comes from global import
                    uleb(&mut sym_buf, k as u64);
                }
                SharedRole::Owner => {
                    uleb(&mut sym_buf, 0); // WASM_SYM_BINDING_GLOBAL
                    uleb(&mut sym_buf, k as u64);
                    uleb(&mut sym_buf, nm.len() as u64);
                    sym_buf.extend_from_slice(nm.as_bytes());
                }
                SharedRole::Local => {
                    uleb(&mut sym_buf, 2); // WASM_SYM_BINDING_LOCAL
                    uleb(&mut sym_buf, k as u64);
                    uleb(&mut sym_buf, nm.len() as u64);
                    sym_buf.extend_from_slice(nm.as_bytes());
                }
            }
        }
        let tsym = sym_id;
        sym_id += 1;
        sym_buf.push(5);
        uleb(&mut sym_buf, 0x10);
        uleb(&mut sym_buf, 0);
        let dsym = sym_id;
        sym_buf.push(1);
        match self.shared {
            SharedRole::Import => {
                uleb(&mut sym_buf, 0x10); // WASM_SYM_UNDEFINED external data symbol
                sym_buf.extend(name("x2w_ht"));
            }
            SharedRole::Owner => {
                uleb(&mut sym_buf, 0); // WASM_SYM_BINDING_GLOBAL
                sym_buf.extend(name("x2w_ht"));
                uleb(&mut sym_buf, 0);
                uleb(&mut sym_buf, 0);
                uleb(&mut sym_buf, ht_len as u64);
            }
            SharedRole::Local => {
                uleb(&mut sym_buf, 2); // WASM_SYM_BINDING_LOCAL
                sym_buf.extend(name("x2w_ht"));
                uleb(&mut sym_buf, 0);
                uleb(&mut sym_buf, 0);
                uleb(&mut sym_buf, ht_len as u64);
            }
        }
        // NO_STRIP: the tab is a gc root (only __start/__stop_x2w_tabs refer to it), and it keeps every entry live.
        let tab_seg_idx = if self.shared == SharedRole::Import { 0u64 } else { 1u64 };
        sym_buf.push(1);
        uleb(&mut sym_buf, 0x82);
        sym_buf.extend(name("x2w_tab"));
        uleb(&mut sym_buf, tab_seg_idx);
        uleb(&mut sym_buf, 0);
 uleb(&mut sym_buf, tab.b.len() as u64);
        sym_buf.push(1);
        uleb(&mut sym_buf, 0x82);
        sym_buf.extend(name("x2w_rtab"));
        uleb(&mut sym_buf, tab_seg_idx + 1);
        uleb(&mut sym_buf, 0);
        uleb(&mut sym_buf, rtab.b.len() as u64);
        let sub = |k: u8, p: Vec<u8>| -> Vec<u8> {
            let mut v = Vec::with_capacity(p.len() + 6);
            v.push(k);
            uleb(&mut v, p.len() as u64);
            v.extend(p);
            v
        };
        let mut tabinfo = name("x2w_tabs");
        uleb(&mut tabinfo, 2);
        uleb(&mut tabinfo, 4); // WASM_SEG_FLAG_RETAIN
        let mut rtabinfo = name("x2w_rtabs");
        uleb(&mut rtabinfo, 2);
        uleb(&mut rtabinfo, 4); // WASM_SEG_FLAG_RETAIN
        let segs = if self.shared == SharedRole::Import {
            vec![tabinfo, rtabinfo]
        } else {
            let mut seginfo = name(".bss.x2w_ht");
            uleb(&mut seginfo, 3);
            uleb(&mut seginfo, 0);
            vec![seginfo, tabinfo, rtabinfo]
        };
        let mut linking = ul(2);
        linking.extend(sub(5, vecb(&segs)));
        linking.extend(sub(8, sym_buf));
        push(&mut sections, 0, linking, Some("linking"));
        let relsec = |target: usize, rels: &mut Vec<Rel>, already_sorted: bool| -> Vec<u8> {
            if !already_sorted {
                rels.sort_by_key(|r| r.off);
            }
            let mut v = Vec::with_capacity(rels.len() * 8 + 16);
            uleb(&mut v, target as u64);
            uleb(&mut v, rels.len() as u64);
            for r in rels.iter() {
                let idx = match r.space {
                    Space::F => fsym[&r.k],
                    Space::G => gsym[r.k as usize],
                    Space::D => dsym,
                    Space::TT => tsym,
                    Space::Ty => r.k,
                };
                v.push(r.rtype);
                uleb(&mut v, r.off as u64);
                uleb(&mut v, idx as u64);
                if matches!(r.rtype, 3 | 4 | 5 | 8 | 9) {
                    sleb(&mut v, r.addend);
                }
            }
            v
        };
        let rc = relsec(code_idx, &mut code_rel, code_sorted);
        push(&mut sections, 0, rc, Some("reloc.CODE"));
        let rd = relsec(data_idx, &mut data_rel, false);
        push(&mut sections, 0, rd, Some("reloc.DATA"));
        if let Some(bi) = bh_idx {
            let rb = relsec(bi, &mut bh_rel, true);
            push(&mut sections, 0, rb, Some("reloc.x2w.bh"));
        }
        let feats: Vec<Vec<u8>> = ["atomics", "simd128", "tail-call", "multivalue", "mutable-globals", "sign-ext", "nontrapping-fptoint", "bulk-memory"]
            .iter()
            .map(|f| {
                let mut v = vec![b'+'];
                v.extend(name(f));
                v
            })
            .collect();
        push(&mut sections, 0, vecb(&feats), Some("target_features"));
        let total_out: usize = 8 + sections.iter().map(|s| s.len()).sum::<usize>();
        let mut out = Vec::with_capacity(total_out);
        out.extend_from_slice(b"\x00asm\x01\x00\x00\x00");
        for s in sections {
            out.extend_from_slice(&s);
        }
        out
    }
}
