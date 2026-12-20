//! Function compiler: CFG + dominator-tree structured control flow, lazy flags, static x87 stack, integer ops.
//! A line-by-line port of x86_to_wasm.py FnCompiler; the SSE half lives in sse.rs.
use crate::front::*;
use crate::inline::{emit_intrinsic, Intr, MathIntr, Snippet};
use crate::wasm::*;
use crate::x87::*;
use iced_x86::Mnemonic as M;
use rustc_hash::{FxHashMap, FxHashSet};
use std::collections::BTreeSet;
use std::rc::Rc;
use std::sync::atomic::{AtomicU8, Ordering};
use std::sync::Arc;

// Virtual local indices (remapped per function to compact physical locals by Code::finalize_locals; all < 128 -> 1-byte ULEB).
// GPRs: eax..edi = 0..7; L_EXPRET = 8 (expected return address param for slim 5x2/5x4/9x2 ABIs).
// x87 ST0/ST1 live in per-instance (thread-local) WASM f64 globals G_ST0/G_ST1.
pub const L_EXPRET: u32 = 8;
pub const L_FA: u32 = 9;
pub const L_FB: u32 = 10;
pub const L_FR: u32 = 11;
pub const L_FC: u32 = 12;
pub const L_CF: u32 = 13;
pub const L_DF: u32 = 19;
pub const L_EA: u32 = 20;
pub const L_RT: u32 = 21;
pub const L_TV: u32 = 22;
pub const L_T0: u32 = 23;
pub const L_T1: u32 = 24;
pub const L_T2: u32 = 25;
pub const L_PC: u32 = 26;
pub const L_SW: u32 = 27;
pub const L_Q0: u32 = 28;
pub const L_Q1: u32 = 29;
pub const L_Q2: u32 = 30;
pub const L_S: u32 = 31;
pub const L_FT0: u32 = 39;
pub const L_FT1: u32 = 40;
#[allow(dead_code)]
pub const L_FZ: u32 = 41;
pub const L_FN: u32 = 42;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Abi {
    Full, // (8xi32) -> (9xi32) [ret, eax..edi]
    A4x2, // (eax,ecx,edx,esp) -> (eax,esp)
    A5x2, // (eax,ecx,edx,esp,expret) -> (eax,esp)
    A4x4, // (eax,ecx,edx,esp) -> (eax,ecx,edx,esp)
    A5x4, // (eax,ecx,edx,esp,expret) -> (eax,ecx,edx,esp)
    A9x2, // (eax..edi,expret) -> (eax,esp)
    /// A resumable variant (snapshot restore): (eax..edi, k) -> (ret, eax..edi); k picks the return site to resume at.
    Resume,
}

impl Abi {
    pub fn name(self) -> &'static str {
        match self {
            Abi::Full => "full",
            Abi::A4x2 => "4x2",
            Abi::A5x2 => "5x2",
            Abi::A4x4 => "4x4",
            Abi::A5x4 => "5x4",
            Abi::A9x2 => "9x2",
            Abi::Resume => "resume",
        }
    }
    pub fn type_idx(self) -> u32 {
        match self {
            Abi::Full => 0,
            Abi::A4x2 => 11,
            Abi::A5x2 => 12,
            Abi::A4x4 => 13,
            Abi::A5x4 => 14,
            Abi::A9x2 => 15,
            Abi::Resume => 1,
        }
    }
    pub fn param_map(self) -> &'static [(u32, u32)] {
        match self {
            Abi::Full => &[(0, 0), (1, 1), (2, 2), (3, 3), (4, 4), (5, 5), (6, 6), (7, 7)],
            Abi::A4x2 | Abi::A4x4 => &[(0, 0), (1, 1), (2, 2), (4, 3)],
            Abi::A5x2 | Abi::A5x4 => &[(0, 0), (1, 1), (2, 2), (4, 3), (L_EXPRET, 4)],
            Abi::A9x2 => &[(0, 0), (1, 1), (2, 2), (3, 3), (4, 4), (5, 5), (6, 6), (7, 7), (L_EXPRET, 8)],
            Abi::Resume => &[(0, 0), (1, 1), (2, 2), (3, 3), (4, 4), (5, 5), (6, 6), (7, 7), (L_PC, 8)],
        }
    }
    pub fn has_param(self, r: u32) -> bool {
        self.param_map().iter().any(|&(vk, _)| vk == r)
    }
}

pub const CF: u8 = 1;
pub const ZF: u8 = 2;
pub const SF: u8 = 4;
pub const OF: u8 = 8;
pub const PF: u8 = 16;
pub const AF: u8 = 32;
pub const ALLF: u8 = 63;
pub const FLAGS6: [u8; 6] = [CF, ZF, SF, OF, PF, AF];

pub fn flag_local(f: u8) -> u32 {
    match f {
        CF => 13,
        ZF => 14,
        SF => 15,
        OF => 16,
        PF => 17,
        _ => 18,
    }
}

/// flags home: Ctx.cf..af (host/rt.h, int32 0/1) relative to XMM home &Ctx.xmm (offset 256, host/cpu.c)
pub fn flag_home(f: u8) -> i64 {
    match f {
        CF => 60 - 256,
        ZF => 64 - 256,
        SF => 68 - 256,
        OF => 72 - 256,
        PF => 76 - 256,
        _ => 84 - 256,
    }
}

pub fn cc_flags(cc: u8) -> u8 {
    match cc {
        CC_O | CC_NO => OF,
        CC_B | CC_AE => CF,
        CC_E | CC_NE => ZF,
        CC_BE | CC_A => CF | ZF,
        CC_S | CC_NS => SF,
        CC_P | CC_NP => PF,
        CC_L | CC_GE => SF | OF,
        _ => ZF | SF | OF,
    }
}

pub const G_BASE: u32 = 0xF9FF_0000;
#[allow(dead_code)]
pub const GSIZE: u32 = 0xFFFF_0000 - G_BASE;
// Keep the standalone dispatcher outside the guest. A 4 MiB table at
// 0x10000 overwrites the first 64 KiB of an image based at 0x400000.
impl ModCfg {
    pub fn standalone_ht(&self) -> u32 {
        if self.g == 0 { 0xffff_0000 - (8 << self.ht_bits) } else { 0x10000 }
    }
}
/// Empty-slot key of the icall hash tables (obj: host/dispatch.c fills it; emit: module.rs). Never an entry VA, so a
/// probe needs no `target != 0` test.
pub const HT_EMPTY: u32 = 0xFFFF_FFFF;

/// End (exclusive) of the guest window in wasm memory. Zero base (host/rt.h): host static data, stack and heap start
/// here, so bulk ops and intrinsics trap on a guest pointer >= gend - g instead of writing host memory. Top base: the
/// end of a 65,535-page memory, where address + G would wrap. Set once by main (--guest-end).
pub static GUEST_END: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0xFFFF_0000);
/// --nan-trace: every x86 NaN fixup site stores its guest VA at [0x1000]; the nan32/nan64 helpers append the VA of
/// a NaN born from non-NaN operands to a circular ring of 8192 at [0x4000] (count [0x1004]). Diagnostic only.
pub static NAN_TRACE: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);
pub fn nan_trace() -> bool { NAN_TRACE.load(std::sync::atomic::Ordering::Relaxed) }
/// x87 signatures (pops, pushes) the flow analysis cannot derive, from patches.X87_SIGS (`--x87-sigs`).
pub static X87_SEEDS: std::sync::OnceLock<FxHashMap<u32, (i32, i32)>> = std::sync::OnceLock::new();
pub fn gsize(g: u32) -> i64 {
    GUEST_END.load(std::sync::atomic::Ordering::Relaxed).wrapping_sub(g) as i64
}
pub const XB: u32 = 0xF000;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum PK {
    Fcmp,
    Sahf,
    Cfk,
    Mul,
    Undef,
    Add,
    Adc,
    Sub,
    Sbb,
    Logic,
    Shl,
    Shr,
    Sar,
    Rol,
    Ror,
    Rc1,
    Bt,
    VarShift,
    Call,
}

/// `fnstsw ax` + `test ah, imm`/`sahf` + jcc fused onto the preceding x87 compare (`FnCompiler::fsw_jcc_fusion`).
#[derive(Clone, Copy)]
pub struct FswFuse {
    /// index of the x87 compare (`fcom`/`fucom`/`ftst`) in the node
    pub cmp: usize,
    /// index of the `fnstsw ax` in the node
    pub fsw: usize,
    /// index of `test ah, imm8` or `sahf` in the node
    pub test: usize,
    /// true when `insns[test]` is `sahf`, false when `test ah, imm8`
    pub is_sahf: bool,
    pub imm: u8,
    /// TOP field the fnstsw would report (static stack depth model)
    pub top: u8,
    /// eax may be read later: the fnstsw AX write is still emitted
    pub ax_live: bool,
    /// L_SW is dead after this compare (no fnstsw in this block or any successor reads it)
    pub skip_sw: bool,
}

pub struct P {
    pub kind: PK,
    pub w: u32,
    pub cnt: u32,
    pub is_cmp: bool,
    /// fused consumers: (condition code if jcc/setcc/cmov, flags read)
    pub fused: Vec<(Option<u8>, u8)>,
    pub mat: u8,
    /// direct-call target of a PK::Call producer, 0 otherwise
    pub tgt: u32,
}

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub enum Key {
    A(u32),
    Tail(Option<u32>),
    Trap(Option<u32>),
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum NK {
    Code,
    Tail(Option<u32>),
    Trap(Option<u32>),
}

#[derive(Clone, Debug)]
pub enum NT {
    Unset,
    Goto,
    GotoCond,
    Cond,
    Tail(u32),
    Switch(Vec<(i64, u32)>),
    DSwitch(Vec<u32>),
    Ret,
    Ijmp,
    Trap,
}

pub struct Node {
    pub kind: NK,
    pub start: Option<u32>,
    pub insns: Vec<Rc<Ins>>,
    pub succ: Vec<usize>,
    pub term: NT,
    pub fall: Option<u32>,
}

#[derive(Clone, Copy, Debug)]
enum TermA {
    Cond(Option<u32>, u32),
    Tail(u32),
    Jmp(u32),
    Switch,
    Ijmp,
    Ret,
    Trap,
}

/// One resume site of a resumable variant (FnCompiler::resume_stubs).
pub struct Stub {
    r: u32,
    call: u32,
    node: usize,
    depth: i32,
    nin: u8,
    skip_xmm: bool,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum CE {
    Loop(usize),
    Block(usize),
    If,
    Sw,
    Dblk,
    Dloop,
    Ret(i64, i32),
}

/// Lock-free cross-thread x87 signature cache (0 = unset, 1 = None, 2 + nin*4 + nout = Some((nin, nout))).
pub struct SharedSigs {
    map: FxHashMap<u32, usize>,
    vals: Vec<AtomicU8>,
}

impl SharedSigs {
    pub fn new(im: &Image) -> Arc<SharedSigs> {
        let mut map = FxHashMap::with_capacity_and_hasher(im.funcs.len(), Default::default());
        let mut idx = 0usize;
        for &a in im.funcs.keys() {
            map.insert(a, idx);
            idx += 1;
        }
        let vals = (0..idx).map(|_| AtomicU8::new(0)).collect();
        Arc::new(SharedSigs { map, vals })
    }
    #[inline]
    pub fn get(&self, e: u32) -> Option<Option<(i32, i32)>> {
        let &i = self.map.get(&e)?;
        let v = self.vals[i].load(Ordering::Relaxed);
        if v == 0 {
            None
        } else if v == 1 {
            Some(None)
        } else {
            let x = (v - 2) as i32;
            Some(Some((x >> 2, x & 3)))
        }
    }
    #[inline]
    pub fn set(&self, e: u32, r: Option<(i32, i32)>) {
        if let Some(&i) = self.map.get(&e) {
            let v = match r {
                None => 1u8,
                Some((nin, nout)) => (2 + ((nin & 3) << 2) + (nout & 3)) as u8,
            };
            self.vals[i].store(v, Ordering::Relaxed);
        }
    }
}

/// module-level configuration of the functions being compiled
#[derive(Clone)]
pub struct ModCfg {
    pub forms: Option<Arc<std::sync::Mutex<crate::oracle::Forms>>>,
    pub observe: bool,
    pub index: FxHashMap<u32, u32>,
    pub thunk: FxHashMap<u32, u32>,
    pub abi: FxHashMap<u32, Abi>,
    pub f_icall: u32,
    pub f_lookup: u32,
    pub f_miss: u32,
    pub f_math: [u32; 7],
    pub f_nan32: u32,
    pub f_nan64: u32,
    pub f_fixps: u32,
    pub f_fixpd: u32,
    pub f_retslow: u32,
    pub f_mxget: u32,
    pub f_mxset: u32,
    pub g_fs: u32,
    pub g_h: u32,
    pub g_fcw: u32,
    pub g_mx: u32,
    pub g_xb: u32,
    pub g_ctx: u32,
    pub g_st0: u32,
    pub g_st1: u32,
    pub g_miss_va: u32,
    pub t_unwind: u32,
    pub ht_bits: u32,
    pub obj: bool,
    pub g: u32,
    /// ST0/ST1 in thread-local WASM f64 globals (P1-TURBO 8x9 ABI)
    pub st_globals: bool,
    pub use_eh: bool,
    pub persite_icall: bool,
    pub slim_abi: bool,
    pub branch_hints: bool,
    /// DR1 superopt: 100% bit-exact EFLAGS dead-op elision, extended fusion, addr_fold everywhere, push coalescing, SIMD splat, NaN hints
    pub superopt: bool,
    /// DR1 fast-nan: IEEE-754 compliant FP without per-op x86 NaN-payload sign/mantissa fixup calls (matches emcc -O2).
    pub fast_nan: bool,
    /// Functions forced to stay lifted C (HOST_FUNCS, probes, diagnostics).
    pub c_only: FxHashSet<u32>,
    /// Instruction VAs that force their containing function to stay lifted C (patches.MID_HOOKS).
    pub mid_hooks: FxHashSet<u32>,
    /// Reject spin-wait loops (`cmp/test [mem]; jcc back`) in obj mode so lifted C emits rn_spin().
    pub check_spin: bool,
    /// direct-call targets replaced by a spliced body (--inline leaves and --intrinsics CRT)
    pub snippets: Arc<FxHashMap<u32, Snippet>>,
    /// functions whose whole body is a CRT intrinsic
    pub intr: Arc<FxHashMap<u32, Intr>>,
    /// verified CRT x87 math intrinsics (_CIsqrt, _ftol2_sse) inlined at direct call sites
    pub math_intr: Arc<FxHashMap<u32, MathIntr>>,
    /// Interprocedural sound XMM live-out mask per function (absent = 0xff conservative).
    pub xmm_live_out: Arc<FxHashMap<u32, u8>>,
    /// PGO-guided indirect call promotion targets: callsite VA -> up to 2 hot target VAs.
    pub ic_targets: Arc<FxHashMap<u32, Vec<u32>>>,
    /// Functions proven not to touch any XMM register (transitively over direct calls).
    pub no_sse: Arc<FxHashSet<u32>>,
    /// Functions proven never to read EAX/AX/AH/AL before overwriting it (transitively over direct calls).
    pub eax_no_read: Arc<FxHashSet<u32>>,
    /// Subset of `eax_no_read` proven to overwrite full EAX/AX on every returning path before returning.
    pub eax_kills: Arc<FxHashSet<u32>>,
}

impl ModCfg {
    pub fn census() -> ModCfg {
        ModCfg {
            forms: None,
            observe: false,
            index: FxHashMap::default(),
            thunk: FxHashMap::default(),
            abi: FxHashMap::default(),
            f_icall: 0,
            f_lookup: 0,
            f_miss: 0,
            f_math: [1, 2, 3, 4, 5, 6, 7],
            f_nan32: 0,
            f_nan64: 0,
            f_fixps: 0,
            f_fixpd: 0,
            f_retslow: 0,
            f_mxget: 0,
            f_mxset: 0,
            g_fs: 0,
            g_h: 1,
            g_fcw: 2,
            g_mx: 3,
            g_xb: 4,
            g_ctx: 5,
            g_st0: 5,
            g_st1: 6,
            g_miss_va: 7,
            t_unwind: 0,
            ht_bits: 0,
            obj: false,
            g: G_BASE,
            st_globals: true,
            use_eh: false,
            persite_icall: false,
            slim_abi: false,
            branch_hints: false,
            superopt: false,
            fast_nan: false,
            c_only: FxHashSet::default(),
            mid_hooks: FxHashSet::default(),
            check_spin: false,
            snippets: Default::default(),
            intr: Default::default(),
            math_intr: Default::default(),
            xmm_live_out: Arc::new(FxHashMap::default()),
            ic_targets: Arc::new(FxHashMap::default()),
            no_sse: Arc::new(FxHashSet::default()),
            eax_no_read: Arc::new(FxHashSet::default()),
            eax_kills: Arc::new(FxHashSet::default()),
        }
    }
}

/// per-thread compilation context: decoder cache, x87 signature memo, module configuration
pub struct Cx<'a> {
    pub lf: Lifter<'a>,
    pub sigs: FxHashMap<u32, Option<(i32, i32)>>,
    pub shared_sigs: Option<Arc<SharedSigs>>,
    pub busy: FxHashSet<u32>,
    pub caller_st0: FxHashMap<u32, bool>,
    pub probe_sigs: FxHashMap<u32, Option<(i32, i32)>>,
    pub no_caller_proof: bool,
    pub m: ModCfg,
}

impl<'a> Cx<'a> {
    pub fn new(im: &'a Image, m: ModCfg) -> Self {
        Cx {
            lf: Lifter::new(im),
            sigs: FxHashMap::default(),
            shared_sigs: None,
            busy: FxHashSet::default(),
            caller_st0: FxHashMap::default(),
            probe_sigs: FxHashMap::default(),
            no_caller_proof: false,
            m,
        }
    }
    pub fn with_shared(im: &'a Image, m: ModCfg, shared: Arc<SharedSigs>) -> Self {
        Cx {
            lf: Lifter::new(im),
            sigs: FxHashMap::default(),
            shared_sigs: Some(shared),
            busy: FxHashSet::default(),
            caller_st0: FxHashMap::default(),
            probe_sigs: FxHashMap::default(),
            no_caller_proof: false,
            m,
        }
    }

    /// (ST args, ST results) of guest function e, None if it cannot be analyzed (memoized, cycles -> None)
    pub fn x87sig(&mut self, e: u32) -> Option<(i32, i32)> {
        if let Some(s) = X87_SEEDS.get().and_then(|m| m.get(&e)) {
            return Some(*s);
        }
        if self.busy.contains(&e) {
            return None;
        }
        if self.no_caller_proof {
            if let Some(s) = self.probe_sigs.get(&e) {
                return *s;
            }
        }
        if let Some(s) = self.sigs.get(&e) {
            return *s;
        }
        if let Some(sh) = &self.shared_sigs {
            if let Some(s) = sh.get(e) {
                if !self.no_caller_proof {
                    self.sigs.insert(e, s);
                }
                return s;
            }
        }
        self.busy.insert(e);
        let mut r = None;
        for foreign in [false, true] {
            let mut fc = FnCompiler::new(self, e, foreign);
            let ok = (|| -> R<()> {
                fc.build(self)?;
                fc.x87_decode()?;
                fc.x87_flow(self, true)?;
                Ok(())
            })();
            if ok.is_ok() {
                r = Some(fc.sig);
                break;
            }
        }
        self.busy.remove(&e);
        if self.no_caller_proof {
            self.probe_sigs.insert(e, r);
        } else {
            self.sigs.insert(e, r);
            if self.busy.is_empty() || r.is_some() {
                if let Some(sh) = &self.shared_sigs {
                    sh.set(e, r);
                }
            }
        }
        r
    }

    /// True if at least one clean (supported, non-conflict) direct caller of `callee` consumes ST0
    /// immediately after `call callee` when `callee`'s signature is treated as unknown.
    /// Strictly 1-hop (`no_caller_proof = true`), reusing `self.lf`/`self.sigs`/`self.shared_sigs`
    /// without polluting them (`probe_sigs` is cleared on exit).
    pub fn caller_proves_st0(&mut self, callee: u32) -> bool {
        if self.no_caller_proof {
            return false;
        }
        if let Some(&v) = self.caller_st0.get(&callee) {
            return v;
        }
        let raw_sites = self.lf.im.direct_call_sites(callee);
        if raw_sites.is_empty() {
            self.caller_st0.insert(callee, false);
            return false;
        }
        let mut by_caller: Vec<(u32, Vec<u32>)> = Vec::new();
        for &(caller, site) in raw_sites {
            if caller == callee {
                continue;
            }
            if let Some((_, v)) = by_caller.iter_mut().find(|(c, _)| *c == caller) {
                v.push(site);
            } else {
                by_caller.push((caller, vec![site]));
            }
        }
        self.no_caller_proof = true;
        self.probe_sigs.clear();
        let inserted_busy = self.busy.insert(callee);
        let mut proved = false;
        'callers: for (caller, sites) in by_caller {
            for foreign in [false, true] {
                let mut fc = FnCompiler::new(self, caller, foreign);
                if fc.build(self).is_err() {
                    continue;
                }
                let mut verified_sites = Vec::new();
                for &n in &fc.rpo_list {
                    for i in &fc.nodes[n].insns {
                        if i.mn == M::Call
                            && !i.far
                            && !i.ops.is_empty()
                            && i.ops[0].t == OT::Imm
                            && i.ops[0].imm as u32 == callee
                            && sites.contains(&i.address)
                        {
                            verified_sites.push(i.address);
                        }
                    }
                }
                if verified_sites.is_empty() {
                    break;
                }
                if fc.x87_decode().is_err() {
                    continue;
                }
                // Fast filter: if caller has no x87 insns at all, it cannot consume ST0 locally after `call callee`
                // unless it directly calls an ST-consuming helper; check x87_flow only when x87s or ST calls exist.
                if fc.x87s.is_empty() {
                    let has_st_call = fc.rpo_list.iter().any(|&n| {
                        fc.nodes[n].insns.iter().any(|i| {
                            i.mn == M::Call
                                && !i.far
                                && !i.ops.is_empty()
                                && i.ops[0].t == OT::Imm
                                && X87_SEEDS.get().and_then(|m| m.get(&(i.ops[0].imm as u32))).map_or(false, |&(cn, _)| cn > 0)
                        })
                    });
                    if !has_st_call {
                        break;
                    }
                }
                if fc.check_supported().is_err() {
                    continue;
                }
                if fc.x87_flow(self, false).is_ok() {
                    if verified_sites.iter().any(|a| fc.call_x87.get(a) == Some(&(0, 1))) {
                        proved = true;
                        break 'callers;
                    }
                    break;
                }
            }
        }
        if inserted_busy {
            self.busy.remove(&callee);
        }
        self.probe_sigs.clear();
        self.no_caller_proof = false;
        self.caller_st0.insert(callee, proved);
        proved
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum StkKind {
    I32,
    F32,
    F64,
}

#[derive(Clone, Copy, Debug)]
pub struct StkEntry {
    pub disp: i64,
    pub size: i64,
    pub kind: StkKind,
    pub local: u32,
    pub age: u32,
}

#[inline]
pub fn is_esp_disp(m: &MemOp) -> Option<i64> {
    if m.base == 4 && m.index == RNONE && m.seg == RNONE && (-0x10000..=0x10000).contains(&m.disp) {
        Some(m.disp)
    } else {
        None
    }
}

pub struct FnCompiler {
    pub entry: u32,
    pub c: Code,
    pub foreign: bool,
    pub foreign_targets: BTreeSet<u32>,
    pub exits: FxHashSet<u32>,
    pub flags_in: u8,
    pub seen: FxHashMap<u32, Rc<Ins>>,
    pub switches: FxHashMap<u32, Vec<u32>>,
    pub nodes: Vec<Node>,
    pub by_addr: FxHashMap<Key, usize>,
    pub rpo_list: Vec<usize>,
    pub rpo: Vec<usize>,
    pub idom: Vec<usize>,
    pub kids: Vec<Vec<usize>>,
    pub loop_hdr: Vec<bool>,
    pub merge: Vec<bool>,
    pub irreducible: bool,
    pub ninsn: usize,
    pub x87s: FxHashMap<u32, Xs>,
    pub ps: Vec<P>,
    pub prod: FxHashMap<u32, usize>,
    pub cons: FxHashMap<u32, Option<usize>>,
    pub has_std: bool,
    pub df_at: FxHashMap<u32, i8>,
    pub df_unknown: bool,
    pub call_x87: FxHashMap<u32, (i32, i32)>,
    /// direct-call targets whose returned flags this function reads
    pub flags_read: Vec<u32>,
    /// (first, second) of direct calls with no flag write between them
    pub call_chain: Vec<(u32, u32)>,
    pub depth_at: FxHashMap<u32, i32>,
    pub depth_after: FxHashMap<u32, i32>,
    pub node_depth: FxHashMap<usize, i32>,
    pub approx: bool,
    pub transparent: bool,
    pub sig: (i32, i32),
    pub depth: i32,
    pub depth_end: i32,
    pub cur: u32,
    pub dispatch: bool,
    pub xu: Vec<u8>,
    pub xw: Vec<u8>,
    pub has_sse: bool,
    pub xmm_entry_load: u8,
    pub xmm_dirty_at_call: FxHashMap<u32, u8>,
    pub xmm_live_after_call: FxHashMap<u32, u8>,
    pub xmm_dirty_at_ret: FxHashMap<u32, u8>,
    /// Bitmask of XMM0..7 promoted from v128 (`L_X+r`) to scalar f32 (`L_XF+r`) in this function.
    pub xmm_scalar_f32: u8,
    /// Subset of `xmm_scalar_f32` that may be partially dirty at a flush point (tracked in `L_XDIRTY`).
    pub xmm_scalar_guard: u8,
    /// Per-block memo of bits already set in `L_XDIRTY` during `emit_node` (reset on block entry & sync call).
    pub xmm_dirty_marked: u8,
    pub shared_ret_xmm: Option<u8>,
    pub in_snippet: bool,
    pub emitted_top: bool,
    pub rel_base: usize,
    pub ctx: Vec<CE>,
    // P1-TURBO state & GPR ABI analysis summary
    pub abi: Abi,
    pub hints: Vec<(usize, u8)>,
    pub shared_ret: Option<(i64, i32)>,
    pub gpr_reads_in: u8,
    pub gpr_writes: u8,
    pub has_store: bool,
    pub has_call_or_tail: bool,
    pub has_non_direct_call: bool,
    pub direct_callees: Vec<u32>,
    pub direct_tail_targets: Vec<u32>,
    pub direct_call_sites: Vec<(u32, u32)>, // (callee_va, call_insn_va)
    pub live_after_call: FxHashMap<u32, u8>,
    pub zero_cs_local: bool,
    pub ret_esp_ok: bool,
    pub saved_cs_local: bool,
    /// direct call sites replaced by a snippet
    pub inlined: u32,
    pub superopt: bool,
    /// Guest VA of a fused `XOp::Cmp` whose `L_SW` output is provably dead (emit only L_FT0/L_FT1).
    pub skip_sw_va: u32,
    // Intra-block [ESP+k] value forwarding cache (Pass 5A)
    pub stk_active: bool,
    pub stk_no_escape: bool,
    pub stk_esp_in: Vec<Option<i64>>,
    pub stk_cur_esp: Option<i64>,
    pub stk_cache: Vec<StkEntry>,
    pub stk_hot: FxHashSet<(u32, i64)>,
    pub stk_seg: u32,
    pub stk_shift_acc: i64,
    pub stk_age: u32,
    pub stk_pending_store: Option<StkEntry>,
    pub stk_pending_load: Option<StkEntry>,
    pub stk_in_pop: bool,
    /// Resumable variant: the return sites it can start at, in resume-index order (`emit_body` keeps the valid ones).
    pub resume: Vec<u32>,
    /// x87 values each kept resume site takes from the callee (0 or 1): what x2w_renter_<nin>_* pops into G_ST0.
    pub resume_nin: Vec<u8>,
    /// Dispatch index of RPO block 0 (the resume stubs come first).
    pub pc_base: usize,
}

const UNSET: usize = usize::MAX;

fn mnem_is(i: &Ins, ms: &[M]) -> bool {
    ms.contains(&i.mn)
}

pub fn is_alu(m: M) -> Option<(PK, u8)> {
    Some(match m {
        M::Add => (PK::Add, ADD),
        M::Sub => (PK::Sub, SUB),
        M::And => (PK::Logic, AND),
        M::Or => (PK::Logic, OR),
        M::Xor => (PK::Logic, XOR),
        M::Adc => (PK::Adc, ADD),
        M::Sbb => (PK::Sbb, SUB),
        M::Cmp => (PK::Sub, SUB),
        M::Test => (PK::Logic, AND),
        _ => return None,
    })
}

pub fn shift_kind(m: M) -> Option<PK> {
    Some(match m {
        M::Shl | M::Sal => PK::Shl,
        M::Shr => PK::Shr,
        M::Sar => PK::Sar,
        M::Rol => PK::Rol,
        M::Ror => PK::Ror,
        _ => return None,
    })
}

pub fn is_simple(i: &Ins) -> bool {
    if i.far {
        return false;
    }
    if i.cls != Cls::Other {
        return true;
    }
    if is_alu(i.mn).is_some() || shift_kind(i.mn).is_some() {
        return true;
    }
    matches!(
        i.mn,
        M::Mov | M::Movzx | M::Movsx | M::Lea | M::Push | M::Pop | M::Inc | M::Dec | M::Neg | M::Not | M::Imul | M::Mul | M::Div | M::Idiv
            | M::Cdq | M::Cwde | M::Cbw | M::Cwd | M::Xchg | M::Bt | M::Bts | M::Btr | M::Btc | M::Bsf | M::Bsr | M::Bswap | M::Shld | M::Shrd
            | M::Nop | M::Leave | M::Cld | M::Std | M::Sahf | M::Lahf | M::Xadd | M::Cmpxchg | M::Call | M::Ret | M::Jmp | M::Int3 | M::Hlt
            | M::Ud2 | M::Stc | M::Clc | M::Cmc | M::Loop | M::Jecxz | M::Pause | M::Lfence | M::Mfence | M::Sfence | M::Prefetchnta
            | M::Prefetcht0 | M::Prefetcht1 | M::Prefetcht2 | M::Rcl | M::Rcr
    )
}

pub fn string_w(i: &Ins) -> u32 {
    if i.is_string() {
        let n = i.name();
        match n.as_bytes().last() {
            Some(b'b') => 8,
            Some(b'w') => 16,
            _ => 32,
        }
    } else {
        0
    }
}

fn string_kind(i: &Ins) -> Option<&'static str> {
    if !i.is_string() {
        return None;
    }
    Some(match i.mn {
        M::Movsb | M::Movsw | M::Movsd => "movs",
        M::Stosb | M::Stosw | M::Stosd => "stos",
        M::Lodsb | M::Lodsw | M::Lodsd => "lods",
        M::Cmpsb | M::Cmpsw | M::Cmpsd => "cmps",
        M::Scasb | M::Scasw | M::Scasd => "scas",
        _ => return None,
    })
}

impl FnCompiler {
    pub fn new(cx: &Cx, entry: u32, foreign: bool) -> FnCompiler {
        let mut c = Code::new(cx.m.g);
        if cx.m.obj {
            c.rel = Some(vec![]);
        }
        FnCompiler {
            entry,
            c,
            foreign,
            foreign_targets: BTreeSet::new(),
            exits: FxHashSet::default(),
            flags_in: 0,
            seen: FxHashMap::default(),
            switches: FxHashMap::default(),
            nodes: vec![],
            by_addr: FxHashMap::default(),
            rpo_list: vec![],
            rpo: vec![],
            idom: vec![],
            kids: vec![],
            loop_hdr: vec![],
            merge: vec![],
            irreducible: false,
            ninsn: 0,
            x87s: FxHashMap::default(),
            ps: vec![],
            prod: FxHashMap::default(),
            cons: FxHashMap::default(),
            has_std: false,
            df_at: FxHashMap::default(),
            df_unknown: false,
            call_x87: FxHashMap::default(),
            flags_read: vec![],
            call_chain: vec![],
            depth_at: FxHashMap::default(),
            depth_after: FxHashMap::default(),
            node_depth: FxHashMap::default(),
            approx: false,
            transparent: false,
            sig: (0, 0),
            depth: 0,
            depth_end: 0,
            cur: entry,
            dispatch: false,
            xu: vec![],
            xw: vec![],
            has_sse: false,
            xmm_entry_load: 0,
            xmm_dirty_at_call: Default::default(),
            xmm_live_after_call: Default::default(),
            xmm_dirty_at_ret: Default::default(),
            xmm_scalar_f32: 0,
            xmm_scalar_guard: 0,
            xmm_dirty_marked: 0,
            shared_ret_xmm: None,
            in_snippet: false,
            emitted_top: false,
            rel_base: 0,
            ctx: vec![],
            abi: Abi::Full,
            hints: vec![],
            shared_ret: None,
            gpr_reads_in: 0,
            gpr_writes: 0,
            has_store: false,
            has_call_or_tail: false,
            has_non_direct_call: false,
            direct_callees: vec![],
            direct_tail_targets: vec![],
            direct_call_sites: vec![],
            live_after_call: FxHashMap::default(),
            zero_cs_local: false,
            ret_esp_ok: false,
            saved_cs_local: false,
            inlined: 0,
            superopt: cx.m.superopt,
            skip_sw_va: 0,
            stk_active: false,
            stk_no_escape: false,
            stk_esp_in: vec![],
            stk_cur_esp: None,
            stk_cache: Vec::with_capacity(16),
            stk_hot: FxHashSet::default(),
            stk_seg: 0,
            stk_shift_acc: 0,
            stk_age: 0,
            stk_pending_store: None,
            stk_pending_load: None,
            stk_in_pop: false,
            resume: vec![],
            resume_nin: vec![],
            pc_base: 0,
        }
    }

    // -- analysis ----------------------------------------------------------------------------------------------------
    fn own_end(&self, cx: &Cx) -> u32 {
        cx.lf.im.entry_after(self.entry).unwrap_or(cx.lf.im.t1)
    }

    fn node_for(&mut self, cx: &Cx, t: Option<u32>, branch: bool) -> usize {
        if let Some(a) = t {
            if let Some(&n) = self.by_addr.get(&Key::A(a)) {
                return n;
            }
        }
        let in_seen = t.map(|a| self.seen.contains_key(&a)).unwrap_or(false);
        if !in_seen {
            let im = cx.lf.im;
            let decodes = |a: u32| im.in_text(a) && decode_at_fast(&im.img, im.base, a);
            let ex = match t {
                Some(a) => a != self.entry && !(im.is_func(a) || self.foreign_targets.contains(&a)) && (branch || decodes(a)),
                None => false,
            };
            if ex {
                self.exits.insert(t.unwrap());
            }
            let tailish = match t {
                Some(a) => a != self.entry && (ex || im.is_func(a) || self.foreign_targets.contains(&a)),
                None => false,
            };
            let (key, kind) = if tailish { (Key::Tail(t), NK::Tail(t)) } else { (Key::Trap(t), NK::Trap(t)) };
            if let Some(&n) = self.by_addr.get(&key) {
                return n;
            }
            let nid = self.nodes.len();
            self.nodes.push(Node { kind, start: t, insns: vec![], succ: vec![], term: NT::Unset, fall: None });
            self.by_addr.insert(key, nid);
            return nid;
        }
        let nid = self.nodes.len();
        self.by_addr.insert(Key::A(t.unwrap()), nid);
        self.nodes.push(Node { kind: NK::Code, start: t, insns: vec![], succ: vec![], term: NT::Unset, fall: None });
        nid
    }

    pub fn build(&mut self, cx: &mut Cx) -> R<()> {
        let body = cx.lf.body(self.entry)?;
        self.seen = body.seen;
        self.switches = body.switches;
        let im = cx.lf.im;
        let mut leaders: FxHashSet<u32> = FxHashSet::default();
        leaders.insert(self.entry);
        let mut term: FxHashMap<u32, TermA> = FxHashMap::default();
        let own_end = self.own_end(cx);
        for (&a, i) in self.seen.iter() {
            let nxt = i.end();
            let op = i.ops.first();
            if matches!(i.cls, Cls::Jcc(_)) || mnem_is(i, &[M::Loop, M::Jecxz]) {
                let op = op.unwrap();
                let t = if op.t == OT::Imm { Some(op.imm as u32) } else { None };
                term.insert(a, TermA::Cond(t, nxt));
                if let Some(t) = t {
                    leaders.insert(t);
                }
                leaders.insert(nxt);
            } else if i.mn == M::Jmp && !i.far {
                let op = op.unwrap();
                if op.t == OT::Imm {
                    let t = op.imm as u32;
                    let mut ta = if t != self.entry && im.is_func(t) { TermA::Tail(t) } else { TermA::Jmp(t) };
                    if self.foreign && matches!(ta, TermA::Jmp(_)) && !(self.entry <= t && t < own_end) {
                        ta = TermA::Tail(t);
                        self.foreign_targets.insert(t);
                    }
                    term.insert(a, ta);
                    leaders.insert(t);
                } else if let Some(sw) = self.switches.get(&a) {
                    term.insert(a, TermA::Switch);
                    leaders.extend(sw.iter().copied());
                } else {
                    term.insert(a, TermA::Ijmp);
                }
            } else if mnem_is(i, &[M::Ret, M::Retf]) {
                term.insert(a, TermA::Ret);
            } else if mnem_is(i, &[M::Int3, M::Hlt, M::Ud2, M::Int, M::Into, M::Int1, M::Iretd]) {
                term.insert(a, TermA::Trap);
            }
        }
        // A resumable variant starts blocks at its return sites (the dispatch loop can enter each one).
        for &r in &self.resume {
            if self.seen.contains_key(&r) {
                leaders.insert(r);
            }
        }
        let e = self.entry;
        let n0 = self.node_for(cx, Some(e), true);
        let mut work = vec![n0];
        let mut done: FxHashSet<usize> = FxHashSet::default();
        while let Some(nid) = work.pop() {
            if !done.insert(nid) {
                continue;
            }
            if self.nodes[nid].kind != NK::Code {
                continue;
            }
            let mut a = self.nodes[nid].start.unwrap();
            let mut insns = vec![];
            let mut fall = None;
            loop {
                let i = self.seen[&a].clone();
                let sz = i.size;
                insns.push(i);
                if term.contains_key(&a) {
                    break;
                }
                let a2 = a.wrapping_add(sz);
                if leaders.contains(&a2) || !self.seen.contains_key(&a2) {
                    fall = Some(a2);
                    break;
                }
                a = a2;
            }
            let last = insns.last().unwrap().clone();
            self.nodes[nid].fall = fall;
            self.nodes[nid].insns = insns;
            let t = term.get(&last.address).copied();
            let (nt, succ): (NT, Vec<usize>) = match t {
                None => {
                    let s = self.node_for(cx, fall, false);
                    (NT::Goto, vec![s])
                }
                Some(TermA::Cond(tt, ff)) => {
                    let tn = self.node_for(cx, tt, true);
                    let fnn = self.node_for(cx, Some(ff), true);
                    if tn != fnn {
                        (NT::Cond, vec![tn, fnn])
                    } else {
                        (NT::GotoCond, vec![tn])
                    }
                }
                Some(TermA::Jmp(t)) => {
                    let s = self.node_for(cx, Some(t), true);
                    (NT::Goto, vec![s])
                }
                Some(TermA::Tail(t)) => (NT::Tail(t), vec![]),
                Some(TermA::Switch) => {
                    let tg = self.switches[&last.address].clone();
                    match self.table_slots(cx, &last, &tg) {
                        Some(slots) => {
                            let mut succ = vec![];
                            for &(_, v) in &slots {
                                let s = self.node_for(cx, Some(v), true);
                                if !succ.contains(&s) {
                                    succ.push(s);
                                }
                            }
                            (NT::Switch(slots), succ)
                        }
                        None => {
                            let cands: Vec<u32> = if !tg.is_empty() {
                                tg
                            } else {
                                let mut s: BTreeSet<u32> = BTreeSet::new();
                                for v in self.switches.values() {
                                    for &x in v {
                                        if self.seen.contains_key(&x) {
                                            s.insert(x);
                                        }
                                    }
                                }
                                for x in self.labels(cx) {
                                    s.insert(x);
                                }
                                s.into_iter().collect()
                            };
                            let mut succ = vec![];
                            for &x in &cands {
                                let s = self.node_for(cx, Some(x), true);
                                if !succ.contains(&s) {
                                    succ.push(s);
                                }
                            }
                            (NT::DSwitch(cands), succ)
                        }
                    }
                }
                Some(TermA::Ret) => (NT::Ret, vec![]),
                Some(TermA::Ijmp) => (NT::Ijmp, vec![]),
                Some(TermA::Trap) => (NT::Trap, vec![]),
            };
            self.nodes[nid].term = nt;
            self.nodes[nid].succ = succ.clone();
            work.extend(succ);
        }
        // reachable order, RPO, dominators
        let nn = self.nodes.len();
        let mut order = vec![];
        let mut visited = vec![false; nn];
        let mut stack: Vec<(usize, usize)> = vec![(0, 0)];
        visited[0] = true;
        while let Some(&(nid, k)) = stack.last() {
            let succ = &self.nodes[nid].succ;
            let mut kk = k;
            let mut pushed = None;
            while kk < succ.len() {
                let s = succ[kk];
                kk += 1;
                if !visited[s] {
                    visited[s] = true;
                    pushed = Some(s);
                    break;
                }
            }
            stack.last_mut().unwrap().1 = kk;
            match pushed {
                Some(s) => stack.push((s, 0)),
                None => {
                    stack.pop();
                    order.push(nid);
                }
            }
        }
        order.reverse();
        let rpo_list = order;
        if self.foreign {
            let mut ft = BTreeSet::new();
            for &n in &rpo_list {
                if let NT::Tail(t) = self.nodes[n].term {
                    if !im.is_func(t) {
                        ft.insert(t);
                    }
                }
            }
            self.foreign_targets = ft;
        }
        let mut rpo = vec![UNSET; nn];
        for (k, &n) in rpo_list.iter().enumerate() {
            rpo[n] = k;
        }
        let mut preds: Vec<Vec<usize>> = vec![vec![]; nn];
        for &n in &rpo_list {
            for &s in &self.nodes[n].succ {
                preds[s].push(n);
            }
        }
        let mut idom = vec![UNSET; nn];
        idom[rpo_list[0]] = rpo_list[0];
        let mut changed = true;
        while changed {
            changed = false;
            for &n in &rpo_list[1..] {
                let ps: Vec<usize> = preds[n].iter().copied().filter(|&p| idom[p] != UNSET).collect();
                if ps.is_empty() {
                    return bad("emitter-error:IndexError");
                }
                let mut new = ps[0];
                for &p in &ps[1..] {
                    let (mut a, mut b) = (p, new);
                    while a != b {
                        while rpo[a] > rpo[b] {
                            a = idom[a];
                        }
                        while rpo[b] > rpo[a] {
                            b = idom[b];
                        }
                    }
                    new = a;
                }
                if idom[n] != new {
                    idom[n] = new;
                    changed = true;
                }
            }
        }
        let mut kids = vec![vec![]; nn];
        for &n in &rpo_list[1..] {
            kids[idom[n]].push(n);
        }
        let root = rpo_list[0];
        let dominates = |a: usize, mut b: usize| -> bool {
            loop {
                if a == b {
                    return true;
                }
                if b == root {
                    return false;
                }
                b = idom[b];
            }
        };
        let mut loop_hdr = vec![false; nn];
        let mut fwd_in = vec![0u32; nn];
        let mut irreducible = false;
        for &n in &rpo_list {
            for &s in &self.nodes[n].succ {
                if rpo[s] <= rpo[n] {
                    if dominates(s, n) {
                        loop_hdr[s] = true;
                    } else {
                        irreducible = true;
                    }
                } else {
                    fwd_in[s] += 1;
                }
            }
        }
        let merge: Vec<bool> = (0..nn).map(|n| rpo[n] != UNSET && fwd_in[n] >= 2).collect();
        self.ninsn = rpo_list.iter().map(|&n| self.nodes[n].insns.len()).sum();
        self.rpo_list = rpo_list;
        self.rpo = rpo;
        self.idom = idom;
        self.kids = kids;
        self.loop_hdr = loop_hdr;
        self.merge = merge;
        self.irreducible = irreducible;
        Ok(())
    }

    fn table_slots(&self, cx: &Cx, i: &Ins, tg: &[u32]) -> Option<Vec<(i64, u32)>> {
        let im = cx.lf.im;
        let t = (i.ops[0].mem.disp & 0xffff_ffff) as i64;
        let tgs: FxHashSet<u32> = tg.iter().copied().collect();
        if tgs.is_empty() {
            return None;
        }
        let mut slots: Vec<(i64, u32)> = vec![];
        let mut cov: FxHashSet<u32> = FxHashSet::default();
        let mut k: i64 = 0;
        while k < 4096 && im.in_image(t + 4 * k + 3) {
            let v = im.u32(t + 4 * k);
            if tgs.contains(&v) {
                slots.push((k, v));
                cov.insert(v);
            } else if cov.len() == tgs.len() || (im.t0 <= v && v < im.t1) {
                break;
            }
            k += 1;
        }
        k = -1;
        while cov.len() != tgs.len() && k > -4096 && im.in_image(t + 4 * k) {
            let v = im.u32(t + 4 * k);
            if !tgs.contains(&v) {
                break;
            }
            slots.push((k, v));
            cov.insert(v);
            k -= 1;
        }
        if !slots.is_empty() && cov.len() == tgs.len() {
            slots.sort_by_key(|s| s.0);
            Some(slots)
        } else {
            None
        }
    }

    fn labels(&self, cx: &Cx) -> Vec<u32> {
        let im = cx.lf.im;
        let nxt = im.entry_after(self.entry).unwrap_or(im.t1);
        let k0 = im.ata.partition_point(|&x| x <= self.entry);
        let k1 = im.ata.partition_point(|&x| x < nxt);
        im.ata[k0..k1.max(k0)].iter().copied().filter(|t| self.seen.contains_key(t)).collect()
    }

    pub fn check_supported(&self) -> R<()> {
        let mut badv: BTreeSet<String> = BTreeSet::new();
        for &n in &self.rpo_list {
            for i in &self.nodes[n].insns {
                if string_kind(i).is_some() {
                    continue;
                }
                if crate::sse::is_sse(i) {
                    if let Err(Unsup(v)) = crate::sse::check(i) {
                        badv.extend(v);
                    }
                    for o in &i.ops {
                        if o.t == OT::Mem && !matches!(o.mem.seg, RNONE | 51 | 50 | 48) {
                            badv.insert(format!("seg:{}", reg_name(o.mem.seg)));
                        }
                    }
                    continue;
                }
                match x87_sem(i) {
                    Ok(Some(_)) => continue,
                    Err(Unsup(v)) => {
                        badv.extend(v);
                        continue;
                    }
                    Ok(None) => {}
                }
                if !is_simple(i) {
                    badv.insert(i.name());
                    continue;
                }
                for o in &i.ops {
                    if o.t == OT::Mem && !matches!(o.mem.seg, RNONE | R_FS | 51 | 50 | 48) {
                        badv.insert(format!("seg:{}", reg_name(o.mem.seg)));
                    }
                    if o.t == OT::Reg && o.reg > 23 {
                        badv.insert(format!("{}:{}", i.name(), reg_name(o.reg)));
                    }
                }
                if i.mn == M::Push && i.ops[0].size != 4 {
                    badv.insert("push16".into());
                }
                if i.mn == M::Pop && i.ops[0].size != 4 {
                    badv.insert("pop16".into());
                }
            }
        }
        if !badv.is_empty() {
            return Err(Unsup(badv.into_iter().collect()));
        }
        Ok(())
    }

    /// (flags read, flags written, kind) of one instruction
    fn rw(&self, i: &Ins) -> (u8, u8, Option<PK>) {
        if let Some(xs) = self.x87s.get(&i.address) {
            return match xs.op {
                XOp::Cmp { flags: true, .. } => (0, ALLF, Some(PK::Fcmp)),
                XOp::Fcmov { cc, .. } => (cc_flags(cc), 0, None),
                _ => (0, 0, None),
            };
        }
        let m = i.mn;
        if matches!(m, M::Comiss | M::Ucomiss | M::Comisd | M::Ucomisd) {
            return (0, ALLF, Some(PK::Fcmp));
        }
        if let Some((k, _)) = is_alu(m) {
            return (if matches!(m, M::Adc | M::Sbb) { CF } else { 0 }, ALLF, Some(k));
        }
        match m {
            M::Inc => return (0, ALLF & !CF, Some(PK::Add)),
            M::Dec => return (0, ALLF & !CF, Some(PK::Sub)),
            M::Neg | M::Cmpxchg => return (0, ALLF, Some(PK::Sub)),
            M::Xadd => return (0, ALLF, Some(PK::Add)),
            M::Rcl | M::Rcr if i.ops.get(1).is_some_and(|o| o.t == OT::Imm && o.imm & 31 == 0) => return (0, 0, None),
            M::Rcl | M::Rcr => return (CF, CF | OF, Some(PK::Rc1)),
            _ => {}
        }
        if let Some(k) = shift_kind(m) {
            let src = i.ops.get(1);
            let rot = matches!(m, M::Rol | M::Ror);
            if src.is_none() || src.unwrap().t == OT::Imm {
                let c = (src.map(|s| s.imm).unwrap_or(1)) & 31;
                if c == 0 {
                    return (0, 0, None);
                }
                return (0, if rot { CF | OF } else { ALLF }, Some(k));
            }
            return (0, if rot { CF | OF } else { ALLF }, Some(PK::VarShift));
        }
        match m {
            M::Shld | M::Shrd => (0, ALLF, Some(PK::VarShift)),
            M::Mul | M::Imul => (0, ALLF, Some(PK::Mul)),
            M::Div | M::Idiv => (0, ALLF, Some(PK::Undef)),
            M::Bt | M::Bts | M::Btr | M::Btc => (0, ALLF & !ZF, Some(PK::Bt)),
            M::Bsf | M::Bsr => (0, ALLF, Some(PK::Logic)),
            M::Sahf => (0, CF | PF | AF | ZF | SF, Some(PK::Sahf)),
            M::Lahf => (CF | PF | AF | ZF | SF, 0, None),
            M::Stc | M::Clc => (0, CF, Some(PK::Cfk)),
            M::Cmc => (CF, CF, Some(PK::Cfk)),
            M::Call if !i.far => (0, ALLF, Some(PK::Call)),
            _ => {
                if matches!(string_kind(i), Some("cmps") | Some("scas")) {
                    return (0, ALLF, Some(PK::Sub));
                }
                match i.cls {
                    Cls::Jcc(cc) | Cls::Setcc(cc) | Cls::Cmov(cc) => (cc_flags(cc), 0, None),
                    Cls::Other => (0, 0, None),
                }
            }
        }
    }

    pub fn flags(&mut self, observe: bool) -> R<()> {
        let mut use_: FxHashMap<usize, u8> = FxHashMap::default();
        let mut defs: FxHashMap<usize, u8> = FxHashMap::default();
        let mut last_w: FxHashMap<usize, [Option<usize>; 6]> = FxHashMap::default();
        let mut guarded = Vec::new();
        let rl = self.rpo_list.clone();
        for &n in &rl {
            let mut cur: [Option<usize>; 6] = [None; 6];
            let mut last: Option<usize> = None;
            let (mut u, mut d) = (0u8, 0u8);
            for ii in 0..self.nodes[n].insns.len() {
                let i = self.nodes[n].insns[ii].clone();
                let (rr, ww, kind) = self.rw(&i);
                let observe_call = observe && kind == Some(PK::Call);
                // REP comparisons with ECX=0 preserve the prior flags. Materialize
                // the old flags and start a new lazy chain only after the merge.
                let conditional = (i.rep != 0 && kind == Some(PK::Sub)) || kind == Some(PK::VarShift);
                let barrier = observe_call || conditional;
                let rr = if observe_call { ww } else { rr };
                if rr != 0 {
                    let mut ps: Vec<Option<usize>> = vec![];
                    for (fi, &f) in FLAGS6.iter().enumerate() {
                        if rr & f != 0 && !ps.contains(&cur[fi]) {
                            ps.push(cur[fi]);
                        }
                    }
                    if !barrier && ps.len() == 1 && last.is_some() && ps[0] == last {
                        let l = last.unwrap();
                        self.cons.insert(i.address, Some(l));
                        let ccx = match i.cls {
                            Cls::Jcc(cc) | Cls::Setcc(cc) | Cls::Cmov(cc) => Some(cc),
                            _ => None,
                        };
                        self.ps[l].fused.push((ccx, rr));
                    } else {
                        self.cons.insert(i.address, None);
                        for (fi, &f) in FLAGS6.iter().enumerate() {
                            if rr & f != 0 {
                                if d & f == 0 {
                                    u |= f;
                                }
                                if let Some(p) = cur[fi] {
                                    self.ps[p].mat |= f;
                                }
                            }
                        }
                    }
                }
                if ww != 0 {
                    let kind = kind.unwrap();
                    let mut w = 32;
                    if !i.ops.is_empty() && !matches!(kind, PK::Call | PK::Sahf | PK::Cfk) {
                        w = i.ops[0].size as u32 * 8;
                    }
                    let sw = string_w(&i);
                    if sw != 0 {
                        w = sw;
                    }
                    let p = self.ps.len();
                    let tgt = match (kind, i.ops.first()) {
                        (PK::Call, Some(o)) if o.t == OT::Imm => o.imm as u32,
                        _ => 0,
                    };
                    // `call a; call b`: b enters with the flags a returned
                    if let (true, Some(p)) = (tgt != 0, last) {
                        if self.ps[p].tgt != 0 {
                            self.call_chain.push((self.ps[p].tgt, tgt));
                        }
                    }
                    self.ps.push(P { kind, w, cnt: 0, is_cmp: i.mn == M::Cmp, fused: vec![], mat: 0, tgt });
                    self.prod.insert(i.address, p);
                    if conditional {
                        guarded.push((p, cur));
                    } else {
                        d |= ww;
                    }
                    for (fi, &f) in FLAGS6.iter().enumerate() {
                        if ww & f != 0 {
                            cur[fi] = Some(p);
                        }
                    }
                    last = if barrier { None } else { Some(p) };
                }
            }
            use_.insert(n, u);
            defs.insert(n, d);
            last_w.insert(n, cur);
        }
        let mut live_in: FxHashMap<usize, u8> = rl.iter().map(|&n| (n, 0u8)).collect();
        let mut changed = true;
        while changed {
            changed = false;
            for &n in rl.iter().rev() {
                let mut out = if observe && self.nodes[n].succ.is_empty() { ALLF } else { 0 };
                for s in &self.nodes[n].succ {
                    out |= live_in.get(s).copied().unwrap_or(0);
                }
                let v = use_[&n] | (out & !defs[&n]);
                if v != live_in[&n] {
                    live_in.insert(n, v);
                    changed = true;
                }
            }
        }
        for &n in &rl {
            let mut out = if observe && self.nodes[n].succ.is_empty() { ALLF } else { 0 };
            for s in &self.nodes[n].succ {
                out |= live_in.get(s).copied().unwrap_or(0);
            }
            for (fi, &f) in FLAGS6.iter().enumerate() {
                if out & f != 0 {
                    if let Some(p) = last_w[&n][fi] {
                        self.ps[p].mat |= f;
                    }
                }
            }
        }
        // A zero shift/REP count forwards the prior definition. Propagate only
        // demanded bits, backwards through consecutive conditional writes.
        for (p, prior) in guarded.into_iter().rev() {
            for (fi, &f) in FLAGS6.iter().enumerate() {
                if self.ps[p].mat & f != 0 {
                    if let Some(q) = prior[fi] {
                        self.ps[q].mat |= f;
                    }
                }
            }
        }
        // flags read before any write: caller's flags from flags home (Ctx.cf..af)
        self.flags_in = live_in[&rl[0]];
        self.flags_read = self.ps.iter().filter(|p| p.tgt != 0 && (p.mat != 0 || !p.fused.is_empty())).map(|p| p.tgt).collect();
        // python iterates prod.values() in insertion order: first failing kind wins
        for p in &self.ps {
            if (p.mat != 0 || !p.fused.is_empty()) && !observe && p.kind == PK::Call {
                return bad("flags-after-call");
            }
        }
        self.has_std = rl.iter().any(|&n| self.nodes[n].insns.iter().any(|i| i.mn == M::Std));
        if self.has_std {
            // df_in: absent = unset; 0/1 known; -1 unknown
            let mut df_in: FxHashMap<usize, i8> = FxHashMap::default();
            df_in.insert(rl[0], 0);
            let mut changed = true;
            while changed {
                changed = false;
                for &n in &rl {
                    let Some(&v0) = df_in.get(&n) else { continue };
                    let mut v = v0;
                    for i in &self.nodes[n].insns {
                        self.df_at.insert(i.address, v);
                        v = match i.mn {
                            M::Std => 1,
                            M::Cld | M::Call => 0,
                            _ => v,
                        };
                    }
                    for &sc in &self.nodes[n].succ {
                        let old = df_in.get(&sc).copied();
                        let new = match old {
                            None => v,
                            Some(o) => {
                                if o == v {
                                    o
                                } else {
                                    -1
                                }
                            }
                        };
                        if Some(new) != old {
                            df_in.insert(sc, new);
                            changed = true;
                        }
                    }
                }
            }
            self.df_unknown = self.df_at.values().any(|&v| v == -1);
        }
        Ok(())
    }

    // -- operand access ----------------------------------------------------------------------------------------------
    pub fn rd_reg(&mut self, r: u8) -> R<()> {
        let c = &mut self.c;
        match r {
            0..=7 => c.get(r as u32),
            8..=15 => {
                let k = ((r - 8) & 3) as u32;
                let sh = if r >= 12 { 8 } else { 0 };
                c.get(k);
                if sh != 0 {
                    c.i32(sh);
                    c.op(SHR_U);
                }
                c.mask(8);
            }
            16..=23 => {
                c.get((r - 16) as u32);
                c.mask(16);
            }
            _ => return bad(reg_name(r)),
        }
        Ok(())
    }

    pub fn wr_reg(&mut self, r: u8) -> R<()> {
        let c = &mut self.c;
        let (k, sh, keep): (u32, i64, i64) = match r {
            0..=7 => {
                c.set(r as u32);
                return Ok(());
            }
            8..=15 => {
                let sh = if r >= 12 { 8 } else { 0 };
                (((r - 8) & 3) as u32, sh, !(0xffi64 << sh) & 0xffff_ffff)
            }
            16..=23 => ((r - 16) as u32, 0, 0xffff_0000),
            _ => return bad(reg_name(r)),
        };
        c.set(L_TV);
        c.get(k);
        c.i32(keep);
        c.op(AND);
        c.get(L_TV);
        if sh != 0 {
            c.i32(sh);
            c.op(SHL);
        }
        c.op(OR);
        c.set(k);
        Ok(())
    }

    pub fn addr(&mut self, cx: &Cx, mem: &MemOp, seg: bool) -> R<()> {
        self.addr_fold(cx, mem, seg, false)?;
        Ok(())
    }

    pub fn addr_fold(&mut self, cx: &Cx, mem: &MemOp, seg: bool, fold_disp: bool) -> R<u32> {
        let mut parts = 0;
        if mem.base != RNONE {
            self.rd_reg(mem.base)?;
            parts += 1;
        }
        if mem.index != RNONE {
            self.rd_reg(mem.index)?;
            if mem.scale > 1 {
                self.c.i32(match mem.scale {
                    2 => 1,
                    4 => 2,
                    _ => 3,
                });
                self.c.op(SHL);
            }
            if parts > 0 {
                self.c.op(ADD);
            }
            parts += 1;
        }
        let mut folded = 0u32;
        if fold_disp && parts > 0 && mem.disp > 0 && mem.disp <= 0x10000 && !(seg && mem.seg == R_FS) {
            if self.c.g.checked_add(mem.disp as u32).is_some() {
                folded = mem.disp as u32;
            }
        }
        if folded == 0 && (mem.disp != 0 || parts == 0) {
            self.c.i32(mem.disp);
            if parts > 0 {
                self.c.op(ADD);
            }
        }
        if seg && mem.seg == R_FS {
            self.c.gget(cx.m.g_fs);
            self.c.op(ADD);
        }
        Ok(folded)
    }

    // -- intra-block [ESP+k] stack-slot value forwarding -------------------------------------------------------------
    pub fn stk_clear(&mut self) {
        self.stk_cache.clear();
        self.stk_pending_store = None;
        self.stk_pending_load = None;
        self.stk_seg = self.stk_seg.wrapping_add(1);
        self.stk_shift_acc = 0;
    }

    pub fn stk_invalidate_range(&mut self, disp: i64, size: i64) {
        let hi = disp + size;
        self.stk_cache.retain(|e| e.disp + e.size <= disp || hi <= e.disp);
    }

    pub fn stk_shift(&mut self, delta: i64) {
        for e in &mut self.stk_cache {
            e.disp += delta;
        }
        self.stk_cache.retain(|e| (-0x10000..=0x10000).contains(&e.disp));
        self.stk_shift_acc += delta;
        if let Some(cur) = self.stk_cur_esp.as_mut() {
            *cur -= delta;
        }
    }

    /// Pre-scan a basic block's instructions to find `(seg, normalized_disp)` keys that are actually read
    /// after an earlier read/write in the same segment. Prevents emitting dead `local.tee` or evicting hot slots.
    fn stk_prescan_hot(&self, insns: &[Rc<Ins>], emit_end: usize, cur_esp_start: Option<i64>) -> FxHashSet<(u32, i64)> {
        let mut hot: FxHashSet<(u32, i64)> = FxHashSet::default();
        let mut seen: Vec<(i64, i64)> = Vec::with_capacity(16); // (norm_disp, size) in current seg
        let mut seg = 0u32;
        let mut shift = 0i64;
        let mut cur_esp = cur_esp_start;
        let mut idx = 0usize;
        let scan_end = insns.len();
        while idx < scan_end {
            let i = &insns[idx];
            if i.mn == M::Pause && idx < emit_end {
                seen.clear();
                seg = seg.wrapping_add(1);
                shift = 0;
                idx += 1;
                while idx < emit_end && insns[idx].mn == M::Pause {
                    idx += 1;
                }
                continue;
            }
            // Check reads of [esp+d] (4B or 8B)
            let is_x87_store = self.x87s.get(&i.address).is_some_and(|xs| matches!(xs.op, XOp::StM(_) | XOp::FnstswM | XOp::Fnstcw));
            let is_x87_rd = self.x87s.get(&i.address).is_some() && !is_x87_store;
            let writes_op0 = i.ops.first().is_some_and(|o| o.t == OT::Mem)
                && (matches!(i.cls, Cls::Setcc(_))
                    || matches!(
                        i.mn,
                        M::Mov | M::Add | M::Sub | M::Adc | M::Sbb | M::And | M::Or | M::Xor | M::Inc | M::Dec
                            | M::Neg | M::Not | M::Shl | M::Shr | M::Sar | M::Rol | M::Ror | M::Rcl | M::Rcr
                            | M::Shld | M::Shrd | M::Bts | M::Btr | M::Btc | M::Pop
                            | M::Movss | M::Movsd | M::Movaps | M::Movups | M::Movapd | M::Movupd | M::Movdqa
                            | M::Movdqu | M::Movlps | M::Movlpd | M::Movhps | M::Movhpd | M::Movd | M::Movq
                            | M::Movntps | M::Movntpd | M::Movntdq | M::Stmxcsr
                    ));
            let mut rd_key: Option<(i64, i64)> = None;
            let mut st_key: Option<(i64, i64)> = None;
            if is_x87_rd {
                if let Some(mo) = i.ops.iter().find(|o| o.t == OT::Mem) {
                    if let Some(d) = is_esp_disp(&mo.mem) {
                        if mo.size == 4 || mo.size == 8 {
                            rd_key = Some((d - shift, mo.size as i64));
                        }
                    }
                }
            } else if is_x87_store {
                if let Some(mo) = i.ops.iter().find(|o| o.t == OT::Mem) {
                    if let Some(d) = is_esp_disp(&mo.mem) {
                        if mo.size == 4 || mo.size == 8 {
                            st_key = Some((d - shift, mo.size as i64));
                        }
                    }
                }
            } else if i.mn != M::Lea {
                if writes_op0 {
                    let mo = &i.ops[0];
                    if let Some(d) = is_esp_disp(&mo.mem) {
                        if (i.mn == M::Mov || i.mn == M::Movss) && mo.size == 4 {
                            st_key = Some((d - shift, 4));
                        }
                    }
                } else {
                    for mo in &i.ops {
                        if mo.t == OT::Mem && (mo.size == 4 || mo.size == 8) {
                            if let Some(d) = is_esp_disp(&mo.mem) {
                                rd_key = Some((d - shift, mo.size as i64));
                                break;
                            }
                        }
                    }
                }
            }
            if let Some((nd, nsz)) = rd_key {
                if seen.iter().any(|&(sd, ssz)| sd == nd && ssz == nsz) {
                    hot.insert((seg, nd));
                } else {
                    seen.push((nd, nsz));
                }
            }
            // Mirror stk_update_after_insn barriers/shifts
            if i.mn == M::Call
                || i.rep != 0
                || i.lock
                || matches!(
                    i.mn,
                    M::Pushad | M::Popad | M::Pusha | M::Popa | M::Enter | M::Leave | M::Xchg | M::Cmpxchg | M::Cmpxchg8b
                        | M::Stosb | M::Stosw | M::Stosd | M::Movsb | M::Movsw | M::Movsd | M::Mfence | M::Lfence | M::Sfence
                )
            {
                seen.clear();
                seg = seg.wrapping_add(1);
                shift = 0;
                idx += 1;
                continue;
            }
            let mut esp_changed = false;
            if (i.gpr_w & (1 << 4)) != 0 || matches!(i.mn, M::Push | M::Pop | M::Pushfd | M::Popfd) {
                esp_changed = true;
                match i.mn {
                    M::Push | M::Pushfd => {
                        let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                        shift += sz;
                        if let Some(c) = cur_esp.as_mut() {
                            *c -= sz;
                        }
                        let lo = -shift;
                        seen.retain(|&(sd, ssz)| sd + ssz <= lo || lo + sz <= sd);
                    }
                    M::Pop | M::Popfd => {
                        let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                        shift -= sz;
                        if let Some(c) = cur_esp.as_mut() {
                            *c += sz;
                        }
                    }
                    M::Sub if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4) && i.ops.get(1).is_some_and(|o| o.t == OT::Imm) => {
                        let d = s32(i.ops[1].imm);
                        shift += d;
                        if let Some(c) = cur_esp.as_mut() {
                            *c -= d;
                        }
                    }
                    M::Add if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4) && i.ops.get(1).is_some_and(|o| o.t == OT::Imm) => {
                        let d = s32(i.ops[1].imm);
                        shift -= d;
                        if let Some(c) = cur_esp.as_mut() {
                            *c += d;
                        }
                    }
                    M::Lea
                        if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4)
                            && i.ops.get(1).is_some_and(|o| o.t == OT::Mem && o.mem.base == 4 && o.mem.index == RNONE && o.mem.seg == RNONE) =>
                    {
                        let d = s32(i.ops[1].mem.disp);
                        shift -= d;
                        if let Some(c) = cur_esp.as_mut() {
                            *c += d;
                        }
                    }
                    _ => {
                        seen.clear();
                        seg = seg.wrapping_add(1);
                        shift = 0;
                        idx += 1;
                        continue;
                    }
                }
            }
            if is_x87_store || writes_op0 {
                if let Some(mo) = i.ops.iter().find(|o| o.t == OT::Mem) {
                    let sz = (mo.size as i64).max(1);
                    if let Some(d) = is_esp_disp(&mo.mem) {
                        let lo = d - shift;
                        seen.retain(|&(sd, ssz)| sd + ssz <= lo || lo + sz <= sd);
                    } else if self.stk_no_escape && mo.mem.base != 4 && mo.mem.index != 4 {
                        if let Some(ce) = cur_esp {
                            seen.retain(|&(sd, ssz)| ce + (sd + shift) + ssz <= 0);
                        } else {
                            seen.clear();
                            seg = seg.wrapping_add(1);
                            shift = 0;
                        }
                    } else {
                        seen.clear();
                        seg = seg.wrapping_add(1);
                        shift = 0;
                    }
                } else {
                    seen.clear();
                    seg = seg.wrapping_add(1);
                    shift = 0;
                }
            }
            if !esp_changed {
                if let Some((nd, nsz)) = st_key {
                    seen.push((nd, nsz));
                }
            }
            idx += 1;
        }
        hot
    }

    pub fn stk_alloc(&mut self, kind: StkKind, disp: i64, size: i64, fast_nan: bool) -> u32 {
        if let Some(e) = self.stk_cache.iter().find(|e| e.disp == disp && e.size == size && e.kind == kind) {
            return e.local;
        }
        let (base, cap) = match kind {
            StkKind::I32 => (L_STK_I32, if fast_nan { 8 } else { 4 }),
            StkKind::F32 => (L_STK_F32, if fast_nan { 12 } else { 6 }),
            StkKind::F64 => (L_STK_F64, if fast_nan { 4 } else { 2 }),
        };
        let in_use = |loc: u32| {
            self.stk_cache.iter().any(|e| e.local == loc)
                || self.stk_pending_store.is_some_and(|e| e.local == loc)
                || self.stk_pending_load.is_some_and(|e| e.local == loc)
        };
        for k in 0..cap {
            let loc = base + k;
            if !in_use(loc) {
                return loc;
            }
        }
        // Evict LRU entry of the same kind (not pinned by pending) and recycle its local immediately.
        let mut best_i: Option<usize> = None;
        for (idx, e) in self.stk_cache.iter().enumerate() {
            if e.kind == kind
                && !self.stk_pending_store.is_some_and(|p| p.local == e.local)
                && !self.stk_pending_load.is_some_and(|p| p.local == e.local)
            {
                if best_i.map_or(true, |b| e.age < self.stk_cache[b].age) {
                    best_i = Some(idx);
                }
            }
        }
        if let Some(i) = best_i {
            return self.stk_cache.remove(i).local;
        }
        base
    }

    fn stk_put(&mut self, mut e: StkEntry) {
        self.stk_invalidate_range(e.disp, e.size);
        self.stk_age = self.stk_age.wrapping_add(1);
        e.age = self.stk_age;
        self.stk_cache.push(e);
    }

    pub fn stk_try_rd_i32(&mut self, m: &MemOp) -> bool {
        if !self.stk_active {
            return false;
        }
        let Some(disp) = is_esp_disp(m) else { return false };
        if let Some(idx) = self.stk_cache.iter().position(|e| e.disp == disp && e.size == 4 && matches!(e.kind, StkKind::I32 | StkKind::F32)) {
            self.stk_age = self.stk_age.wrapping_add(1);
            self.stk_cache[idx].age = self.stk_age;
            let (loc, kind) = (self.stk_cache[idx].local, self.stk_cache[idx].kind);
            self.c.get(loc);
            if kind == StkKind::F32 {
                self.c.op(0xbc); // i32.reinterpret_f32
            }
            return true;
        }
        false
    }

    pub fn stk_try_rd_f32(&mut self, m: &MemOp) -> bool {
        if !self.stk_active {
            return false;
        }
        let Some(disp) = is_esp_disp(m) else { return false };
        if let Some(idx) = self.stk_cache.iter().position(|e| e.disp == disp && e.size == 4 && matches!(e.kind, StkKind::F32 | StkKind::I32)) {
            self.stk_age = self.stk_age.wrapping_add(1);
            self.stk_cache[idx].age = self.stk_age;
            let (loc, kind) = (self.stk_cache[idx].local, self.stk_cache[idx].kind);
            self.c.get(loc);
            if kind == StkKind::I32 {
                self.c.op(0xbe); // f32.reinterpret_i32
            }
            return true;
        }
        false
    }

    pub fn stk_try_rd_f64(&mut self, m: &MemOp) -> bool {
        if !self.stk_active {
            return false;
        }
        let Some(disp) = is_esp_disp(m) else { return false };
        if let Some(idx) = self.stk_cache.iter().position(|e| e.disp == disp && e.size == 8 && e.kind == StkKind::F64) {
            self.stk_age = self.stk_age.wrapping_add(1);
            self.stk_cache[idx].age = self.stk_age;
            let loc = self.stk_cache[idx].local;
            self.c.get(loc);
            return true;
        }
        false
    }

    pub fn stk_record_load_miss(&mut self, m: &MemOp, kind: StkKind, size: i64, fast_nan: bool) {
        if !self.stk_active || self.stk_pending_load.is_some() {
            return;
        }
        let Some(disp) = is_esp_disp(m) else { return };
        if !self.stk_hot.contains(&(self.stk_seg, disp - self.stk_shift_acc)) {
            return;
        }
        let loc = self.stk_alloc(kind, disp, size, fast_nan);
        self.c.tee(loc);
        self.stk_pending_load = Some(StkEntry { disp, size, kind, local: loc, age: 0 });
    }

    pub fn stk_record_store(&mut self, m: &MemOp, kind: StkKind, size: i64, fast_nan: bool) {
        if !self.stk_active || self.stk_in_pop {
            return;
        }
        let Some(disp) = is_esp_disp(m) else { return };
        if !self.stk_hot.contains(&(self.stk_seg, disp - self.stk_shift_acc)) {
            return;
        }
        let loc = self.stk_alloc(kind, disp, size, fast_nan);
        self.c.tee(loc);
        self.stk_pending_store = Some(StkEntry { disp, size, kind, local: loc, age: 0 });
    }

    /// Analyze whether this function is a non-escaping leaf with exact constant `esp - entry_esp` at every block.
    /// When true, non-ESP heap stores cannot alias private stack frame slots (`esp_off + disp + size <= 0`).
    fn analyze_stk_esp(&mut self) {
        self.stk_no_escape = false;
        self.stk_esp_in.clear();
        let nn = self.nodes.len();
        if nn == 0 || self.rpo_list.is_empty() {
            return;
        }
        let mut esp_in: Vec<Option<Option<i64>>> = vec![None; nn];
        esp_in[self.rpo_list[0]] = Some(Some(0));
        let mut escaped = false;
        let mut changed = true;
        while changed && !escaped {
            changed = false;
            for &n in &self.rpo_list {
                let Some(mut eo) = esp_in[n] else { continue };
                if matches!(self.nodes[n].kind, NK::Tail(_)) {
                    escaped = true;
                    break;
                }
                for i in &self.nodes[n].insns {
                    if i.mn == M::Call || i.rep != 0 || matches!(i.mn, M::Pushad | M::Popad | M::Pusha | M::Popa | M::Enter | M::Leave) {
                        escaped = true;
                        break;
                    }
                    // Reject any escape of ESP's address or value into another register or memory.
                    if i.mn == M::Lea {
                        let dst_is_esp = i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4);
                        if !dst_is_esp && i.ops.get(1).is_some_and(|o| o.t == OT::Mem && (o.mem.base == 4 || o.mem.index == 4)) {
                            escaped = true;
                            break;
                        }
                    } else {
                        for (oi, o) in i.ops.iter().enumerate() {
                            if o.t == OT::Mem && o.mem.index == 4 {
                                escaped = true;
                                break;
                            }
                            if o.t == OT::Reg && o.reg == 4 {
                                let ok = (oi == 0 && matches!(i.mn, M::Add | M::Sub | M::Cmp | M::Test))
                                    || (oi == 1 && matches!(i.mn, M::Cmp | M::Test));
                                if !ok {
                                    escaped = true;
                                    break;
                                }
                            }
                        }
                        if escaped {
                            break;
                        }
                    }
                    match i.mn {
                        M::Push | M::Pushfd => {
                            let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                            eo = eo.and_then(|v| v.checked_sub(sz));
                        }
                        M::Pop | M::Popfd => {
                            let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                            eo = eo.and_then(|v| v.checked_add(sz));
                        }
                        M::Sub if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4) && i.ops.get(1).is_some_and(|o| o.t == OT::Imm) => {
                            eo = eo.and_then(|v| v.checked_sub(s32(i.ops[1].imm)));
                        }
                        M::Add if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4) && i.ops.get(1).is_some_and(|o| o.t == OT::Imm) => {
                            eo = eo.and_then(|v| v.checked_add(s32(i.ops[1].imm)));
                        }
                        M::Lea
                            if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4)
                                && i.ops.get(1).is_some_and(|o| o.t == OT::Mem && o.mem.base == 4 && o.mem.index == RNONE && o.mem.seg == RNONE) =>
                        {
                            eo = eo.and_then(|v| v.checked_add(s32(i.ops[1].mem.disp)));
                        }
                        M::Ret => {}
                        _ if i.gpr_w & (1 << 4) != 0 => {
                            eo = None;
                            escaped = true;
                            break;
                        }
                        _ => {}
                    }
                }
                if escaped || eo.is_none() {
                    escaped = true;
                    break;
                }
                for &s in &self.nodes[n].succ {
                    let merged = match esp_in[s] {
                        None => Some(eo),
                        Some(prev) if prev == eo => Some(prev),
                        Some(_) => Some(None),
                    };
                    if merged != esp_in[s] {
                        esp_in[s] = merged;
                        changed = true;
                    }
                }
            }
        }
        if !escaped && self.rpo_list.iter().all(|&n| matches!(esp_in[n], Some(Some(_)))) {
            self.stk_no_escape = true;
            self.stk_esp_in = esp_in.into_iter().map(|v| v.flatten()).collect();
        }
    }

    fn stk_handle_non_esp_store(&mut self, m: &MemOp) {
        if self.stk_no_escape && m.base != 4 && m.index != 4 {
            if let Some(cur_esp) = self.stk_cur_esp {
                // Only slots strictly inside this function's private stack frame (< entry_esp) are alias-free.
                self.stk_cache.retain(|e| cur_esp + e.disp + e.size <= 0);
                return;
            }
        }
        self.stk_handle_non_esp_store_clear();
    }

    fn stk_handle_non_esp_store_clear(&mut self) {
        self.stk_clear();
    }

    /// Update intra-block [ESP+k] cache after emitting x86 instruction `i` (conservative and total over all x86 ops).
    fn stk_update_after_insn(&mut self, i: &Ins) {
        let pend_st = self.stk_pending_store.take();
        let pend_ld = self.stk_pending_load.take();
        if !self.stk_active {
            return;
        }
        if i.mn == M::Call
            || i.rep != 0
            || i.lock
            || matches!(
                i.mn,
                M::Pushad | M::Popad | M::Pusha | M::Popa | M::Enter | M::Leave | M::Xchg | M::Cmpxchg | M::Cmpxchg8b
                    | M::Stosb | M::Stosw | M::Stosd | M::Movsb | M::Movsw | M::Movsd | M::Pause | M::Mfence | M::Lfence | M::Sfence
            )
        {
            self.stk_clear();
            return;
        }
        // 1. Handle ESP modifications
        let mut esp_changed = false;
        if (i.gpr_w & (1 << 4)) != 0 || matches!(i.mn, M::Push | M::Pop | M::Pushfd | M::Popfd) {
            esp_changed = true;
            match i.mn {
                M::Push | M::Pushfd => {
                    let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                    self.stk_shift(sz);
                    self.stk_invalidate_range(0, sz);
                }
                M::Pop | M::Popfd => {
                    let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                    self.stk_shift(-sz);
                }
                M::Sub if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4) && i.ops.get(1).is_some_and(|o| o.t == OT::Imm) => {
                    self.stk_shift(s32(i.ops[1].imm));
                }
                M::Add if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4) && i.ops.get(1).is_some_and(|o| o.t == OT::Imm) => {
                    self.stk_shift(-s32(i.ops[1].imm));
                }
                M::Lea
                    if i.ops.first().is_some_and(|o| o.t == OT::Reg && o.reg == 4)
                        && i.ops.get(1).is_some_and(|o| o.t == OT::Mem && o.mem.base == 4 && o.mem.index == RNONE && o.mem.seg == RNONE) =>
                {
                    self.stk_shift(-s32(i.ops[1].mem.disp));
                }
                _ => {
                    self.stk_clear();
                    return;
                }
            }
        }
        // 2. Handle memory writes (exact invalidation for [esp+d], conservative clear/filter for non-ESP writes)
        let mut wrote_mem = false;
        let is_x87_store = self.x87s.get(&i.address).is_some_and(|xs| matches!(xs.op, XOp::StM(_) | XOp::FnstswM | XOp::Fnstcw));
        let is_x87_read_only = self.x87s.get(&i.address).is_some() && !is_x87_store;
        if is_x87_store {
            wrote_mem = true;
            if let Some(mo) = i.ops.iter().find(|o| o.t == OT::Mem) {
                let sz = (mo.size as i64).max(2);
                if let Some(d) = is_esp_disp(&mo.mem) {
                    self.stk_invalidate_range(d, sz);
                } else {
                    self.stk_handle_non_esp_store(&mo.mem);
                }
            } else {
                self.stk_clear();
            }
        } else if !is_x87_read_only {
            let writes_op0 = i.ops.first().is_some_and(|o| o.t == OT::Mem)
                && (matches!(i.cls, Cls::Setcc(_))
                    || matches!(
                        i.mn,
                        M::Mov | M::Add | M::Sub | M::Adc | M::Sbb | M::And | M::Or | M::Xor | M::Inc | M::Dec
                            | M::Neg | M::Not | M::Shl | M::Shr | M::Sar | M::Rol | M::Ror | M::Rcl | M::Rcr
                            | M::Shld | M::Shrd | M::Bts | M::Btr | M::Btc | M::Pop
                            | M::Movss | M::Movsd | M::Movaps | M::Movups | M::Movapd | M::Movupd | M::Movdqa
                            | M::Movdqu | M::Movlps | M::Movlpd | M::Movhps | M::Movhpd | M::Movd | M::Movq
                            | M::Movntps | M::Movntpd | M::Movntdq | M::Stmxcsr
                    ));
            if writes_op0 {
                wrote_mem = true;
                let mo = &i.ops[0];
                let sz = (mo.size as i64).max(1);
                if let Some(d) = is_esp_disp(&mo.mem) {
                    self.stk_invalidate_range(d, sz);
                } else {
                    self.stk_handle_non_esp_store(&mo.mem);
                }
            } else if i.ops.iter().any(|o| o.t == OT::Mem) {
                // Verify pure-read memory op; otherwise conservatively clear cache.
                let pure_read = matches!(i.cls, Cls::Cmov(_))
                    || matches!(
                        i.mn,
                        M::Cmp | M::Test | M::Lea | M::Bt | M::Mov | M::Movzx | M::Movsx | M::Add | M::Sub
                            | M::Adc | M::Sbb | M::And | M::Or | M::Xor | M::Imul | M::Mul | M::Div | M::Idiv
                            | M::Bsf | M::Bsr | M::Push | M::Prefetchnta | M::Prefetcht0 | M::Prefetcht1 | M::Prefetcht2
                    )
                    || crate::sse::is_sse(i);
                if !pure_read {
                    self.stk_clear();
                    return;
                }
            }
        }
        // 3. Commit pending store or load entry into cache
        if !esp_changed {
            if let Some(e) = pend_st {
                self.stk_put(e);
            } else if !wrote_mem {
                if let Some(e) = pend_ld {
                    self.stk_put(e);
                }
            }
        }
    }

    pub fn rd(&mut self, cx: &Cx, o: &Op, w: Option<u32>) -> R<()> {
        let w = w.unwrap_or(o.size as u32 * 8);
        match o.t {
            OT::Reg => self.rd_reg(o.reg)?,
            OT::Imm => self.c.i32(o.imm & mask_of(w) as i64),
            OT::Mem => {
                if w == 32 && self.stk_try_rd_i32(&o.mem) {
                    return Ok(());
                }
                let d = self.addr_fold(cx, &o.mem, true, true)?;
                let off = self.c.g + d;
                self.c.load(w, Some(off), false);
                if w == 32 {
                    self.stk_record_load_miss(&o.mem, StkKind::I32, 4, cx.m.fast_nan);
                }
            }
        }
        Ok(())
    }

    /// value(): pushes the (masked) value. Memory: address first.
    pub fn wr(&mut self, cx: &mut Cx, o: &Op, w: Option<u32>, value: &mut dyn FnMut(&mut Self, &mut Cx) -> R<()>) -> R<()> {
        let w = w.unwrap_or(o.size as u32 * 8);
        if o.t == OT::Reg {
            let r = o.reg;
            if r <= 7 {
                value(self, cx)?;
                self.c.set(r as u32);
                Ok(())
            } else if r <= 23 {
                let (k, sh, keep): (u32, i64, i64) = if r <= 15 {
                    let sh = if r >= 12 { 8 } else { 0 };
                    (((r - 8) & 3) as u32, sh, !(0xffi64 << sh) & 0xffff_ffff)
                } else {
                    ((r - 16) as u32, 0, 0xffff_0000)
                };
                self.c.get(k);
                self.c.i32(keep);
                self.c.op(AND);
                value(self, cx)?;
                if sh != 0 {
                    self.c.i32(sh);
                    self.c.op(SHL);
                }
                self.c.op(OR);
                self.c.set(k);
                Ok(())
            } else {
                bad(reg_name(r))
            }
        } else {
            let d = self.addr_fold(cx, &o.mem, true, true)?;
            value(self, cx)?;
            if w == 32 {
                self.stk_record_store(&o.mem, StkKind::I32, 4, cx.m.fast_nan);
            }
            let off = self.c.g + d;
            self.c.store(w, Some(off));
            Ok(())
        }
    }

    // -- flags -------------------------------------------------------------------------------------------------------
    fn fexpr(&mut self, p: usize, f: u8) -> R<()> {
        let (k, w, cnt) = (self.ps[p].kind, self.ps[p].w, self.ps[p].cnt);
        let c = &mut self.c;
        if k == PK::Fcmp {
            match f {
                CF => c.get(L_FA),
                ZF => c.get(L_FB),
                PF => c.get(L_FR),
                _ => c.i32(0),
            }
            return Ok(());
        }
        if k == PK::Sahf {
            c.get(L_FA);
            c.i32(match f {
                CF => 0,
                PF => 2,
                AF => 4,
                ZF => 6,
                _ => 7,
            });
            c.op(SHR_U);
            c.i32(1);
            c.op(AND);
            return Ok(());
        }
        if matches!(k, PK::Cfk | PK::Mul) && (f == CF || f == OF || k == PK::Cfk) {
            c.get(L_FA);
            return Ok(());
        }
        if k == PK::Rc1 {
            c.get(if f == CF { L_FA } else { L_FB });
            return Ok(());
        }
        if k == PK::Undef {
            c.i32(0);
            return Ok(());
        }
        let w = w as i64;
        let cnt = cnt as i64;
        match f {
            ZF => {
                c.get(L_FR);
                c.op(EQZ);
            }
            SF => {
                c.get(L_FR);
                c.i32(w - 1);
                c.op(SHR_U);
                if matches!(k, PK::Rol | PK::Ror) {
                    c.i32(1);
                    c.op(AND);
                }
            }
            PF => {
                c.get(L_FR);
                c.i32(0xff);
                c.ops(&[AND, POPCNT]);
                c.i32(1);
                c.op(AND);
                c.i32(1);
                c.op(XOR);
            }
            CF => match k {
                PK::Add => {
                    c.get(L_FR);
                    c.get(L_FA);
                    c.op(LT_U);
                }
                PK::Adc => {
                    c.get(L_FR);
                    c.get(L_FA);
                    c.op(LT_U);
                    c.get(L_FC);
                    c.get(L_FR);
                    c.get(L_FA);
                    c.ops(&[EQ, AND, OR]);
                }
                PK::Sub => {
                    c.get(L_FA);
                    c.get(L_FB);
                    c.op(LT_U);
                }
                PK::Sbb => {
                    c.get(L_FA);
                    c.get(L_FB);
                    c.op(LT_U);
                    c.get(L_FC);
                    c.get(L_FA);
                    c.get(L_FB);
                    c.ops(&[EQ, AND, OR]);
                }
                PK::Logic => c.i32(0),
                PK::Shl => {
                    c.get(L_FA);
                    c.i32(if cnt <= w { w - cnt } else { 0 });
                    c.op(SHR_U);
                    c.i32(if cnt <= w { 1 } else { 0 });
                    c.op(AND);
                }
                PK::Shr => {
                    c.get(L_FA);
                    c.i32(cnt - 1);
                    c.op(SHR_U);
                    c.i32(1);
                    c.op(AND);
                }
                PK::Sar => {
                    c.get(L_FA);
                    c.sx(w as u32);
                    c.i32((cnt - 1).min(31));
                    c.op(SHR_S);
                    c.i32(1);
                    c.op(AND);
                }
                PK::Rol => {
                    c.get(L_FR);
                    c.i32(1);
                    c.op(AND);
                }
                PK::Ror => {
                    c.get(L_FR);
                    c.i32(w - 1);
                    c.op(SHR_U);
                    c.i32(1);
                    c.op(AND);
                }
                PK::Bt => c.get(L_FR),
                _ => return bad(format!("cf-of-{}", pk_name(k))),
            },
            OF => match k {
                PK::Add | PK::Adc => {
                    c.get(L_FA);
                    c.get(L_FR);
                    c.op(XOR);
                    c.get(L_FB);
                    c.get(L_FR);
                    c.ops(&[XOR, AND]);
                    c.i32(w - 1);
                    c.op(SHR_U);
                    c.i32(1);
                    c.op(AND);
                }
                PK::Sub | PK::Sbb => {
                    c.get(L_FA);
                    c.get(L_FB);
                    c.op(XOR);
                    c.get(L_FA);
                    c.get(L_FR);
                    c.ops(&[XOR, AND]);
                    c.i32(w - 1);
                    c.op(SHR_U);
                    c.i32(1);
                    c.op(AND);
                }
                PK::Logic | PK::Sar | PK::Bt => c.i32(0),
                PK::Shl => {
                    c.get(L_FR);
                    c.i32(w - 1);
                    c.op(SHR_U);
                    self.fexpr(p, CF)?;
                    self.c.op(XOR);
                }
                PK::Shr => {
                    c.get(L_FA);
                    c.i32(w - 1);
                    c.op(SHR_U);
                }
                PK::Rol => {
                    c.get(L_FR);
                    c.i32(w - 1);
                    c.op(SHR_U);
                    c.get(L_FR);
                    c.op(XOR);
                    c.i32(1);
                    c.op(AND);
                }
                PK::Ror => {
                    c.get(L_FR);
                    c.i32(w - 1);
                    c.op(SHR_U);
                    c.get(L_FR);
                    c.i32(w - 2);
                    c.ops(&[SHR_U, XOR]);
                    c.i32(1);
                    c.op(AND);
                }
                _ => return bad(format!("of-of-{}", pk_name(k))),
            },
            _ => {
                // AF
                if matches!(k, PK::Add | PK::Adc | PK::Sub | PK::Sbb) {
                    c.get(L_FA);
                    c.get(L_FB);
                    c.op(XOR);
                    c.get(L_FR);
                    c.op(XOR);
                    c.i32(4);
                    c.op(SHR_U);
                    c.i32(1);
                    c.op(AND);
                } else {
                    c.i32(0);
                }
            }
        }
        Ok(())
    }

    fn flag(&mut self, p: Option<usize>, f: u8) -> R<()> {
        match p {
            None => {
                self.c.get(flag_local(f));
                Ok(())
            }
            Some(p) => self.fexpr(p, f),
        }
    }

    /// push condition cc. If bool01 is false (jcc/cmov), any non-zero counts as true.
    pub fn cond(&mut self, cc: u8, p: Option<usize>, bool01: bool) -> R<()> {
        if let Some(pp) = p {
            let (kind, w) = (self.ps[pp].kind, self.ps[pp].w);
            if self.superopt && kind == PK::Sub && matches!(cc, CC_E | CC_NE) && !self.needs_fab(pp) {
                let c = &mut self.c;
                c.get(L_FR);
                if cc == CC_E {
                    c.op(EQZ);
                } else if bool01 {
                    c.i32(0);
                    c.op(NE);
                }
                return Ok(());
            }
            let c = &mut self.c;
            if kind == PK::Sub && matches!(cc, CC_E | CC_NE | CC_B | CC_AE | CC_BE | CC_A | CC_L | CC_GE | CC_LE | CC_G) {
                let sg = matches!(cc, CC_L | CC_GE | CC_LE | CC_G);
                c.get(L_FA);
                if sg {
                    c.sx(w);
                }
                c.get(L_FB);
                if sg {
                    c.sx(w);
                }
                c.op(match cc {
                    CC_E => EQ,
                    CC_NE => NE,
                    CC_B => LT_U,
                    CC_AE => GE_U,
                    CC_BE => LE_U,
                    CC_A => GT_U,
                    CC_L => LT_S,
                    CC_GE => GE_S,
                    CC_LE => LE_S,
                    _ => GT_S,
                });
                return Ok(());
            }
            if kind == PK::Logic && matches!(cc, CC_E | CC_NE | CC_S | CC_NS | CC_L | CC_GE | CC_LE | CC_G | CC_BE | CC_A) {
                c.get(L_FR);
                if matches!(cc, CC_E | CC_BE) {
                    c.op(EQZ);
                } else if matches!(cc, CC_NE | CC_A) {
                    if bool01 {
                        c.i32(0);
                        c.op(NE);
                    }
                } else {
                    c.sx(w);
                    c.i32(0);
                    c.op(match cc {
                        CC_S | CC_L => LT_S,
                        CC_NS | CC_GE => GE_S,
                        CC_LE => LE_S,
                        _ => GT_S,
                    });
                }
                return Ok(());
            }
            if kind == PK::Add && matches!(cc, CC_E | CC_NE) {
                c.get(L_FR);
                if cc == CC_E {
                    c.op(EQZ);
                } else if bool01 {
                    c.i32(0);
                    c.op(NE);
                }
                return Ok(());
            }
        }
        let neg = matches!(cc, CC_NO | CC_AE | CC_NE | CC_A | CC_NS | CC_NP | CC_GE | CC_G);
        let base = match cc {
            CC_NO => CC_O,
            CC_AE => CC_B,
            CC_NE => CC_E,
            CC_A => CC_BE,
            CC_NS => CC_S,
            CC_NP => CC_P,
            CC_GE => CC_L,
            CC_G => CC_LE,
            x => x,
        };
        match base {
            CC_O => self.flag(p, OF)?,
            CC_B => self.flag(p, CF)?,
            CC_E => self.flag(p, ZF)?,
            CC_S => self.flag(p, SF)?,
            CC_P => self.flag(p, PF)?,
            CC_BE => {
                self.flag(p, CF)?;
                self.flag(p, ZF)?;
                self.c.op(OR);
            }
            CC_L => {
                self.flag(p, SF)?;
                self.flag(p, OF)?;
                self.c.op(XOR);
            }
            _ => {
                self.flag(p, ZF)?;
                self.flag(p, SF)?;
                self.flag(p, OF)?;
                self.c.ops(&[XOR, OR]);
            }
        }
        if neg {
            self.c.op(EQZ);
        }
        Ok(())
    }

    fn cond_of(&mut self, i: &Ins, bool01: bool) -> R<()> {
        if i.mn == M::Loop {
            return Ok(());
        }
        let cc = match i.cls {
            Cls::Jcc(cc) | Cls::Setcc(cc) | Cls::Cmov(cc) => cc,
            _ => return bad("cond"),
        };
        let p = self.cons.get(&i.address).copied().flatten();
        self.cond(cc, p, bool01)
    }

    fn can_fuse_cmp_test_cc(&self, ip: &Ins, cc: u8, il_addr: u32) -> bool {
        let Some(&pid) = self.prod.get(&ip.address) else { return false };
        let p = &self.ps[pid];
        if p.mat != 0 || p.fused.len() != 1 || self.cons.get(&il_addr).copied().flatten() != Some(pid) {
            return false;
        }
        if ip.mn == M::Cmp {
            return matches!(cc, CC_E | CC_NE | CC_B | CC_AE | CC_BE | CC_A | CC_L | CC_GE | CC_LE | CC_G);
        }
        if ip.mn == M::Test {
            return matches!(cc, CC_E | CC_NE | CC_S | CC_NS | CC_L | CC_GE | CC_LE | CC_G | CC_BE | CC_A);
        }
        false
    }

    fn emit_cmp_test_cond(&mut self, cx: &Cx, ip: &Ins, cc: u8, bool01: bool) -> R<()> {
        let (d, s) = (ip.ops[0], ip.ops[1]);
        let w = d.size as u32 * 8;
        if ip.mn == M::Cmp {
            let sg = matches!(cc, CC_L | CC_GE | CC_LE | CC_G);
            self.rd(cx, &d, None)?;
            if sg {
                self.c.sx(w);
            }
            self.rd(cx, &s, Some(w))?;
            if sg {
                self.c.sx(w);
            }
            self.c.op(match cc {
                CC_E => EQ,
                CC_NE => NE,
                CC_B => LT_U,
                CC_AE => GE_U,
                CC_BE => LE_U,
                CC_A => GT_U,
                CC_L => LT_S,
                CC_GE => GE_S,
                CC_LE => LE_S,
                _ => GT_S,
            });
            return Ok(());
        }
        if d.t == OT::Reg && s.t == OT::Reg && d.reg == s.reg {
            if matches!(cc, CC_E | CC_NE | CC_BE | CC_A) && (12..=15).contains(&d.reg) {
                let k = ((d.reg - 8) & 3) as u32;
                self.c.get(k);
                self.c.i32(0xff00);
                self.c.op(AND);
            } else {
                self.rd(cx, &d, None)?;
            }
        } else {
            self.rd(cx, &d, None)?;
            self.rd(cx, &s, Some(w))?;
            self.c.op(AND);
        }
        let c = &mut self.c;
        if matches!(cc, CC_E | CC_BE) {
            c.op(EQZ);
        } else if matches!(cc, CC_NE | CC_A) {
            if bool01 {
                c.i32(0);
                c.op(NE);
            }
        } else {
            c.sx(w);
            c.i32(0);
            c.op(match cc {
                CC_S | CC_L => LT_S,
                CC_NS | CC_GE => GE_S,
                CC_LE => LE_S,
                _ => GT_S,
            });
        }
        Ok(())
    }

    /// True when instruction `i` touches neither L_FT0, L_FT1, L_SW, nor EFLAGS (and if `!allow_ax_w`,
    /// does not write EAX/AX/AH/AL), so it can safely sit between `fcom`, `fnstsw ax`, `test ah`/`sahf`, and `jcc`.
    fn is_fsw_intervening_safe(&self, i: &Ins, allow_ax_w: bool) -> bool {
        if i.far || i.is_string() || i.mn == M::Call || self.prod.contains_key(&i.address) {
            return false;
        }
        if let Some(xs) = self.x87s.get(&i.address) {
            return matches!(
                xs.op,
                XOp::LdM(MK::F32 | MK::F64 | MK::I16 | MK::I32 | MK::I64)
                    | XOp::LdSt(_)
                    | XOp::LdC(_)
                    | XOp::StSt(_)
                    | XOp::StM(MK::F32 | MK::F64)
                    | XOp::Fxch(_)
                    | XOp::Nop
            );
        }
        if matches!(i.mn, M::Mov | M::Movzx | M::Movsx | M::Lea | M::Nop) {
            if !allow_ax_w && (i.gpr_w & 1) != 0 {
                return false;
            }
            // Reject segment-register movs just in case.
            if i.ops.iter().any(|o| o.t == OT::Reg && o.reg >= 24) {
                return false;
            }
            return true;
        }
        false
    }

    /// MSVC's x87 compare idiom `fcom*/fucom*; [safe]*; fnstsw ax; [safe]*; (test ah, imm8 | sahf); [safe]*; jcc`,
    /// where the test/sahf's flags reach only the jcc. The branch is then a function of the four compare outcomes
    /// alone, emitted as direct f64 compares on L_FT0/L_FT1 (`emit_fsw_test_jcc`), skipping dead L_SW computation
    /// (`skip_sw`), status-word select chains, Ctx.fsw memory loads, AH extraction, and parity popcnt.
    fn fsw_jcc_fusion(&self, cx: &Cx, x: usize, insns: &[Rc<Ins>], term: &NT) -> Option<FswFuse> {
        let n = insns.len();
        if !cx.m.superopt || !matches!(term, NT::Cond) || n < 4 {
            return None;
        }
        let il = &insns[n - 1];
        let Cls::Jcc(cc) = il.cls else { return None };
        let &pid = self.cons.get(&il.address)?.as_ref()?;
        let p = &self.ps[pid];
        if p.mat != 0 || p.fused.len() != 1 {
            return None;
        }
        // Walk backward from n-2 to find the producer of il's EFLAGS (test ah, imm8 or sahf).
        let mut test_idx = n - 2;
        loop {
            if self.prod.get(&insns[test_idx].address) == Some(&pid) {
                break;
            }
            if test_idx <= 2 || !self.is_fsw_intervening_safe(&insns[test_idx], true) {
                return None;
            }
            test_idx -= 1;
        }
        let it = &insns[test_idx];
        let (is_sahf, imm) = if it.mn == M::Test
            && it.ops.len() == 2
            && it.ops[0].t == OT::Reg
            && it.ops[0].reg == 12
            && it.ops[1].t == OT::Imm
        {
            (false, it.ops[1].imm as u8)
        } else if it.mn == M::Sahf && (cc_flags(cc) & OF) == 0 {
            (true, 0u8)
        } else {
            return None;
        };
        // Walk backward from test_idx-1 to find `fnstsw ax` across safe non-EAX-writing instructions.
        let mut fsw_idx = test_idx - 1;
        loop {
            if self.x87s.get(&insns[fsw_idx].address).is_some_and(|xs| matches!(xs.op, XOp::FnstswAx)) {
                break;
            }
            if fsw_idx <= 1 || !self.is_fsw_intervening_safe(&insns[fsw_idx], false) {
                return None;
            }
            fsw_idx -= 1;
        }
        // Walk backward from fsw_idx-1 to find `fcom`/`fucom`/`ftst` (`XOp::Cmp { flags: false }`).
        let mut cmp_idx = fsw_idx - 1;
        loop {
            if self
                .x87s
                .get(&insns[cmp_idx].address)
                .is_some_and(|xs| matches!(xs.op, XOp::Cmp { flags: false, .. }))
            {
                break;
            }
            if cmp_idx == 0 || !self.is_fsw_intervening_safe(&insns[cmp_idx], true) {
                return None;
            }
            cmp_idx -= 1;
        }
        let d = *self.depth_at.get(&insns[fsw_idx].address)?;
        // Check whether AX written by `fnstsw ax` is read by anything in this block (other than `test_idx`) or after.
        let mut ax_live_opt: Option<bool> = None;
        for j in (fsw_idx + 1)..(n - 1) {
            if j == test_idx {
                continue;
            }
            let (rs, ks, _, _) = self.insn_gpr_rw(&insns[j]);
            if rs & 1 != 0 {
                ax_live_opt = Some(true);
                break;
            }
            if ks & 1 != 0 {
                ax_live_opt = Some(false);
                break;
            }
        }
        let ax_live = ax_live_opt.unwrap_or_else(|| !self.ax_dead_after(cx, x));
        let skip_sw = !ax_live && self.sw_dead_after(cx, x);
        Some(FswFuse {
            cmp: cmp_idx,
            fsw: fsw_idx,
            test: test_idx,
            is_sahf,
            imm,
            top: ((8 - d) & 7) as u8,
            ax_live,
            skip_sw,
        })
    }

    /// True when local `L_SW` is never read by any reachable `fnstsw` before being overwritten by `Cmp`/`Fxam`
    /// (or function exit when `!cx.m.observe`).
    fn sw_dead_after(&self, cx: &Cx, x: usize) -> bool {
        if cx.m.observe {
            return false;
        }
        let mut seen: FxHashSet<usize> = FxHashSet::default();
        let mut stack: Vec<usize> = self.nodes[x].succ.clone();
        while let Some(n) = stack.pop() {
            if !seen.insert(n) {
                continue;
            }
            if seen.len() > 256 {
                return false;
            }
            let nd = &self.nodes[n];
            match nd.kind {
                NK::Trap(_) | NK::Tail(_) => continue,
                NK::Code => {}
            }
            let mut killed = false;
            for i in &nd.insns {
                if let Some(xs) = self.x87s.get(&i.address) {
                    match xs.op {
                        XOp::FnstswAx | XOp::FnstswM => return false,
                        XOp::Cmp { flags: false, .. } | XOp::Fxam => {
                            killed = true;
                            break;
                        }
                        _ => {}
                    }
                }
            }
            if killed || matches!(nd.term, NT::Ret | NT::Tail(_) | NT::Trap | NT::Unset) {
                continue;
            }
            stack.extend(nd.succ.iter().copied());
        }
        true
    }

    /// True when AX (eax bits 0..15, all a skipped `fnstsw ax` would write) is overwritten before any read on every
    /// path out of node `x`. Overwrites are full eax writes, later `fnstsw ax`, and proven EAX-clobbering CRT/math
    /// intrinsics (`memcpy`/`memset`/`strlen`/`_ftol2_sse`); other calls, returns, tails, indirect jumps, switches
    /// and partial writes count as reads (conservative).
    fn ax_dead_after(&self, cx: &Cx, x: usize) -> bool {
        let bit = 1u8;
        let mut seen: FxHashSet<usize> = FxHashSet::default();
        let mut stack: Vec<usize> = self.nodes[x].succ.clone();
        while let Some(n) = stack.pop() {
            if !seen.insert(n) {
                continue;
            }
            if seen.len() > 256 {
                return false;
            }
            let nd = &self.nodes[n];
            match nd.kind {
                NK::Trap(_) => continue,
                NK::Tail(_) => return false,
                NK::Code => {}
            }
            let mut killed = false;
            for i in &nd.insns {
                if i.mn == M::Call {
                    if let Some(op) = i.ops.first() {
                        if op.t == OT::Imm {
                            let t = op.imm as u32;
                            if cx.m.intr.contains_key(&t)
                                || matches!(cx.m.math_intr.get(&t), Some(MathIntr::Ftol2Sse(_) | MathIntr::Ftol2))
                                || cx.m.eax_kills.contains(&t)
                            {
                                killed = true;
                                break;
                            }
                            if cx.m.eax_no_read.contains(&t) {
                                continue;
                            }
                        } else if op.t == OT::Mem
                            && op.mem.base == RNONE
                            && op.mem.index == RNONE
                            && cx.lf.im.iat.contains(&(op.mem.disp as u32))
                        {
                            // Win32 IAT __stdcall APIs never read EAX as an input argument.
                            continue;
                        }
                    }
                    return false;
                }
                if self.x87s.get(&i.address).is_some_and(|xs| matches!(xs.op, XOp::FnstswAx)) {
                    killed = true;
                    break;
                }
                let (rs, ks, _, _) = self.insn_gpr_rw(i);
                if rs & bit != 0 {
                    return false;
                }
                if ks & bit != 0 {
                    killed = true;
                    break;
                }
            }
            if killed {
                continue;
            }
            if !matches!(nd.term, NT::Goto | NT::GotoCond | NT::Cond) {
                return false;
            }
            stack.extend(nd.succ.iter().copied());
        }
        true
    }

    /// Branch condition of `(test ah, imm | sahf); j<cc>` after `fnstsw ax`, evaluated for each compare outcome with
    /// the same status word the Cmp lowering models (GT 0, LT C0, EQ C3, unordered C3|C2|C0; TOP from static depth),
    /// then emitted as the equivalent f64 predicate on ST0 (L_FT0) and the source (L_FT1).
    fn emit_fsw_test_jcc(&mut self, f: FswFuse, cc: u8) {
        const SW: [u32; 4] = [0, 0x100, 0x4000, 0x4500]; // GT, LT, EQ, UN
        let mut t = 0u8;
        for (o, &sw) in SW.iter().enumerate() {
            let ah = (((sw | ((f.top as u32) << 11)) >> 8) & 0xff) as u8;
            let taken = if f.is_sahf {
                let (sf, zf, pf, cf) = (ah & 0x80 != 0, ah & 0x40 != 0, ah & 0x04 != 0, ah & 0x01 != 0);
                match cc {
                    CC_B => cf,
                    CC_AE => !cf,
                    CC_E => zf,
                    CC_NE => !zf,
                    CC_BE => cf || zf,
                    CC_A => !cf && !zf,
                    CC_S => sf,
                    CC_NS => !sf,
                    CC_P => pf,
                    CC_NP => !pf,
                    _ => unreachable!(),
                }
            } else {
                let r = ah & f.imm;
                let (zf, sf, pf) = (r == 0, r & 0x80 != 0, r.count_ones() % 2 == 0);
                // test clears CF and OF
                match cc {
                    CC_O | CC_B => false,
                    CC_NO | CC_AE => true,
                    CC_E | CC_BE => zf,
                    CC_NE | CC_A => !zf,
                    CC_S | CC_L => sf,
                    CC_NS | CC_GE => !sf,
                    CC_P => pf,
                    CC_NP => !pf,
                    CC_LE => zf || sf,
                    _ => !zf && !sf,
                }
            };
            t |= (taken as u8) << o;
        }
        // Ordered f64 compares are false on NaN, so a set without UN maps directly and a set with UN is the negation
        // of its ordered complement. For !(EQ) = LT|GT|UN, IEEE-754 f64.ne is a single instruction.
        let neg = t & 8 != 0;
        let s = if neg { !t & 7 } else { t };
        let c = &mut self.c;
        let pair = |c: &mut Code, op: u8| {
            c.get(L_FT0);
            c.get(L_FT1);
            c.op(op);
        };
        if s == 4 && neg {
            pair(c, F64_NE);
            return;
        }
        match s {
            0 => {
                c.i32(neg as i64);
                return;
            }
            1 => pair(c, F64_GT),
            2 => pair(c, F64_LT),
            4 => pair(c, F64_EQ),
            3 => {
                pair(c, F64_LT);
                pair(c, F64_GT);
                c.op(OR);
            }
            5 => pair(c, F64_GE),
            6 => pair(c, F64_LE),
            _ => {
                c.get(L_FT0);
                c.get(L_FT0);
                c.op(F64_EQ);
                c.get(L_FT1);
                c.get(L_FT1);
                c.ops(&[F64_EQ, AND]);
            }
        }
        if neg {
            c.op(EQZ);
        }
    }

    fn can_fuse_stack_jcc(&self, cx: &Cx, insns: &[Rc<Ins>], term: &NT) -> bool {
        if insns.len() < 2 || !matches!(term, NT::Cond) {
            return false;
        }
        let (ip, il) = (&insns[insns.len() - 2], &insns[insns.len() - 1]);
        let Cls::Jcc(cc) = il.cls else { return false };
        let Some(&pid) = self.prod.get(&ip.address) else { return false };
        let p = &self.ps[pid];
        if p.fused.len() != 1 || self.cons.get(&il.address).copied().flatten() != Some(pid) {
            return false;
        }
        if let Some(xs) = self.x87s.get(&ip.address) {
            if cx.m.superopt && p.mat == 0 && matches!(xs.op, XOp::Cmp { flags: true, .. }) {
                return matches!(cc, CC_A | CC_AE | CC_B | CC_BE | CC_E | CC_NE | CC_P | CC_NP);
            }
            return false;
        }
        if ip.mn == M::Cmp && p.mat == CF && (p.w == 8 || p.w == 16) && matches!(cc, CC_E | CC_NE) {
            return true;
        }
        if p.mat != 0 {
            return false;
        }
        if ip.mn == M::Cmp {
            return matches!(cc, CC_E | CC_NE | CC_B | CC_AE | CC_BE | CC_A | CC_L | CC_GE | CC_LE | CC_G);
        }
        if ip.mn == M::Test {
            return matches!(cc, CC_E | CC_NE | CC_S | CC_NS | CC_L | CC_GE | CC_LE | CC_G | CC_BE | CC_A);
        }
        if matches!(ip.mn, M::Or | M::And) && ip.ops.len() == 2 && ip.ops[0].t == OT::Reg && ip.ops[1].t == OT::Reg && ip.ops[0].reg == ip.ops[1].reg {
            return matches!(cc, CC_E | CC_NE | CC_S | CC_NS | CC_L | CC_GE | CC_LE | CC_G | CC_BE | CC_A);
        }
        if cx.m.superopt {
            if matches!(ip.mn, M::Comiss | M::Ucomiss | M::Comisd | M::Ucomisd) {
                return matches!(cc, CC_A | CC_AE | CC_B | CC_BE | CC_E | CC_NE | CC_P | CC_NP);
            }
            if matches!(ip.mn, M::Inc | M::Dec) && ip.ops[0].t == OT::Reg && ip.ops[0].reg <= 7 {
                return matches!(cc, CC_E | CC_NE | CC_S | CC_NS);
            }
            if matches!(ip.mn, M::Add | M::Sub) && ip.ops[0].t == OT::Reg && ip.ops[0].reg <= 7 {
                return matches!(cc, CC_E | CC_NE | CC_S | CC_NS);
            }
            if matches!(ip.mn, M::And | M::Or | M::Xor) && ip.ops[0].t == OT::Reg && ip.ops[0].reg <= 7 {
                return matches!(cc, CC_E | CC_NE | CC_S | CC_NS | CC_L | CC_GE | CC_LE | CC_G | CC_BE | CC_A);
            }
        }
        false
    }

    fn emit_fp_jcc_cond(&mut self, dbl: bool, cc: u8, load_a: &mut dyn FnMut(&mut Self) -> R<()>, load_b: &mut dyn FnMut(&mut Self) -> R<()>) -> R<()> {
        let (op_eq, op_ne, op_lt, op_gt, op_ge) = if dbl {
            (F64_EQ, F64_NE, F64_LT, F64_GT, F64_GE)
        } else {
            (F32_EQ, F32_NE, F32_LT, F32_GT, F32_GE)
        };
        match cc {
            CC_A => {
                load_a(self)?;
                load_b(self)?;
                self.c.op(op_gt);
            }
            CC_AE => {
                load_a(self)?;
                load_b(self)?;
                self.c.op(op_ge);
            }
            CC_B => {
                load_a(self)?;
                load_b(self)?;
                self.c.ops(&[op_ge, EQZ]);
            }
            CC_BE => {
                load_a(self)?;
                load_b(self)?;
                self.c.ops(&[op_gt, EQZ]);
            }
            CC_E | CC_NE => {
                let (la, lb) = if dbl { (L_FT0, L_FT1) } else { (crate::sse::L_SA, crate::sse::L_SB) };
                load_a(self)?;
                self.c.set(la);
                load_b(self)?;
                self.c.set(lb);
                let c = &mut self.c;
                c.get(la);
                c.get(lb);
                c.op(op_lt);
                c.get(la);
                c.get(lb);
                c.ops(&[op_gt, OR]);
                if cc == CC_E {
                    c.op(EQZ);
                }
            }
            CC_P | CC_NP => {
                let (la, lb) = if dbl { (L_FT0, L_FT1) } else { (crate::sse::L_SA, crate::sse::L_SB) };
                load_a(self)?;
                self.c.set(la);
                load_b(self)?;
                self.c.set(lb);
                let c = &mut self.c;
                let cmp = if cc == CC_P { op_ne } else { op_eq };
                let comb = if cc == CC_P { OR } else { AND };
                c.get(la);
                c.get(la);
                c.op(cmp);
                c.get(lb);
                c.get(lb);
                c.ops(&[cmp, comb]);
            }
            _ => return bad("fp-jcc-cc"),
        }
        Ok(())
    }

    fn emit_stack_jcc_cond(&mut self, cx: &Cx, ip: &Ins, cc: u8) -> R<()> {
        if let Some(xs) = self.x87s.get(&ip.address).copied() {
            if let XOp::Cmp { src, flags: true } = xs.op {
                let s0 = self.st(0, None)?;
                let sk = match src {
                    Src::St(rm) => self.st(rm as i32, None)?,
                    _ => return bad("fcomi-src"),
                };
                return self.emit_fp_jcc_cond(
                    true,
                    cc,
                    &mut |me| {
                        me.c.get(s0);
                        Ok(())
                    },
                    &mut |me| {
                        me.c.get(sk);
                        Ok(())
                    },
                );
            }
        }
        if matches!(ip.mn, M::Comiss | M::Ucomiss | M::Comisd | M::Ucomisd) {
            let dbl = matches!(ip.mn, M::Comisd | M::Ucomisd);
            let (o0, o1) = (ip.ops[0], ip.ops[1]);
            return self.emit_fp_jcc_cond(
                dbl,
                cc,
                &mut |me| me.fsrc(cx, &o0, dbl),
                &mut |me| me.fsrc(cx, &o1, dbl),
            );
        }
        let d = ip.ops[0];
        let w = d.size as u32 * 8;
        let pid = self.prod.get(&ip.address).copied();
        if ip.mn == M::Cmp && pid.map(|id| self.ps[id].mat == CF).unwrap_or(false) {
            let s = ip.ops[1];
            self.rd(cx, &d, None)?;
            self.rd(cx, &s, Some(w))?;
            let c = &mut self.c;
            c.op(SUB);
            c.tee(L_FR);
            c.i32(31);
            c.op(SHR_U);
            c.set(L_CF);
            c.get(L_FR);
            if cc == CC_E {
                c.op(EQZ);
            }
            return Ok(());
        }
        if matches!(ip.mn, M::Inc | M::Dec) {
            let r = d.reg as u32;
            let c = &mut self.c;
            c.get(r);
            c.i32(1);
            c.op(if ip.mn == M::Inc { ADD } else { SUB });
            c.tee(r);
            match cc {
                CC_E => c.op(EQZ),
                CC_NE => {}
                CC_S => {
                    c.i32(0);
                    c.op(LT_S);
                }
                _ => {
                    c.i32(0);
                    c.op(GE_S);
                }
            }
            return Ok(());
        }
        if matches!(ip.mn, M::Add | M::Sub | M::And | M::Or | M::Xor)
            && !(matches!(ip.mn, M::Or | M::And) && ip.ops[1].t == OT::Reg && ip.ops[1].reg == d.reg)
        {
            let s = ip.ops[1];
            let r = d.reg as u32;
            if ip.mn == M::Xor && s.t == OT::Reg && s.reg == d.reg {
                self.c.i32(0);
                self.c.tee(r);
            } else {
                self.c.get(r);
                self.rd(cx, &s, Some(32))?;
                let (_, opc) = is_alu(ip.mn).unwrap();
                self.c.op(opc);
                self.c.tee(r);
            }
            let c = &mut self.c;
            if matches!(cc, CC_E | CC_BE) {
                c.op(EQZ);
            } else if matches!(cc, CC_NE | CC_A) {
                // truthy on stack
            } else {
                c.i32(0);
                c.op(match cc {
                    CC_S | CC_L => LT_S,
                    CC_NS | CC_GE => GE_S,
                    CC_LE => LE_S,
                    _ => GT_S,
                });
            }
            return Ok(());
        }
        if ip.mn == M::Cmp {
            return self.emit_cmp_test_cond(cx, ip, cc, false);
        }
        // test / or r,r / and r,r
        self.emit_cmp_test_cond(cx, ip, cc, false)
    }

    pub fn spill(&mut self, p: usize) -> R<()> {
        for &f in &FLAGS6 {
            if self.ps[p].mat & f != 0 {
                self.fexpr(p, f)?;
                self.c.set(flag_local(f));
            }
        }
        Ok(())
    }

    fn needs_fab(&self, p: usize) -> bool {
        let p = &self.ps[p];
        if p.is_cmp {
            return true;
        }
        match p.kind {
            PK::Logic => false,
            PK::Add | PK::Sub => {
                if p.mat & (CF | OF | AF) != 0 {
                    return true;
                }
                for &(cc, r) in &p.fused {
                    match cc {
                        Some(cc) => {
                            if cc_flags(cc) & (CF | OF | AF) != 0 {
                                return true;
                            }
                        }
                        None => {
                            if r & (CF | OF | AF) != 0 {
                                return true;
                            }
                        }
                    }
                }
                false
            }
            _ => true,
        }
    }

    fn needs_fr(&self, p: usize) -> bool {
        let p = &self.ps[p];
        if p.kind != PK::Sub || p.mat & !CF != 0 {
            return true;
        }
        for &(cc, r) in &p.fused {
            match cc {
                Some(cc) => {
                    if !matches!(cc, CC_E | CC_NE | CC_B | CC_AE | CC_BE | CC_A | CC_L | CC_GE | CC_LE | CC_G) {
                        return true;
                    }
                }
                None => {
                    if r != CF {
                        return true;
                    }
                }
            }
        }
        false
    }

    pub fn used(&self, p: Option<usize>) -> bool {
        match p {
            None => false,
            Some(p) => self.ps[p].mat != 0 || !self.ps[p].fused.is_empty(),
        }
    }

    // -- instructions ------------------------------------------------------------------------------------------------
    fn op_uses_esp(o: &Op) -> bool {
        match o.t {
            OT::Reg => reg32_of(o.reg) == 4,
            OT::Mem => o.mem.base == 4 || o.mem.index == 4,
            OT::Imm => false,
        }
    }

    fn push_val(&mut self, cx: &Cx, o: &Op) -> R<()> {
        if cx.m.superopt && !Self::op_uses_esp(o) {
            let c = &mut self.c;
            c.get(4);
            c.i32(4);
            c.op(SUB);
            c.tee(4);
            self.rd(cx, o, Some(32))?;
            self.c.stg(32);
            return Ok(());
        }
        self.rd(cx, o, Some(32))?;
        let c = &mut self.c;
        c.set(L_T0);
        c.get(4);
        c.i32(4);
        c.op(SUB);
        c.tee(4);
        c.get(L_T0);
        c.stg(32);
        Ok(())
    }

    /// local index of ST(k) at depth d (default: the current instruction's)
    pub fn st(&self, k: i32, d: Option<i32>) -> R<u32> {
        let d = d.unwrap_or(self.depth);
        let j = d - 1 - k;
        if !(0..8).contains(&j) {
            return bad("x87-stack-range");
        }
        Ok(L_S + j as u32)
    }

    fn st_gget(&mut self, cx: &Cx, g: u32) {
        self.c.gget(g);
        if cx.m.obj {
            self.c.op(0xbf); // f64.reinterpret_i64 (Emscripten webassembly.py only parses i32/i64 global inits)
        }
    }

    fn st_gset(&mut self, cx: &Cx, g: u32) {
        if cx.m.obj {
            self.c.op(0xbd); // i64.reinterpret_f64
        }
        self.c.gset(g);
    }

    fn sync_x87_out(&mut self, cx: &Cx, nin: i32) -> R<()> {
        if self.transparent || nin <= 0 {
            return Ok(());
        }
        let d = self.depth;
        if nin >= 1 {
            if d >= 1 {
                let l = self.st(0, None)?;
                self.c.get(l);
            } else {
                self.c.f64(0.0);
            }
            self.st_gset(cx, cx.m.g_st0);
        }
        if nin >= 2 {
            if d >= 2 {
                let l = self.st(1, None)?;
                self.c.get(l);
            } else {
                self.c.f64(0.0);
            }
            self.st_gset(cx, cx.m.g_st1);
        }
        Ok(())
    }

    fn push_gprs(&mut self, regs: &[u32]) {
        for &r in regs {
            self.c.get(r);
        }
    }

    fn callsig(&self, cx: &mut Cx, t: u32) -> (i32, i32) {
        cx.x87sig(t).unwrap_or((0, 0))
    }

    /// target guest address (a direct call/jump) or None (address in L_T1).
    /// Returns (callee Abi, unpacked) where `unpacked` means full-ABI results were already stored to 0..7 and L_RT.
    pub fn call_to(&mut self, cx: &mut Cx, target: Option<u32>, tail: bool, nxt: Option<u32>) -> R<(Abi, bool)> {
        if cx.m.observe {
            for f in FLAGS6 {
                self.c.i32(XB as i64 + flag_home(f));
                self.c.get(flag_local(f));
                self.c.store(32, Some(0));
            }
        }
        let skip_xmm = !tail && target.map_or(false, |t| cx.m.no_sse.contains(&t) && cx.m.index.contains_key(&t));
        if self.has_sse && !skip_xmm {
            let fm = self.xmm_dirty_at_call.get(&self.cur).copied().unwrap_or_else(|| self.xw.iter().fold(0u8, |a, &r| a | (1u8 << r)));
            self.xmm_flush_mask(cx, fm);
        }
        if let Some(t) = target {
            if let Some(&f) = cx.m.index.get(&t) {
                let nin = if self.transparent { 0 } else { self.callsig(cx, t).0 };
                self.sync_x87_out(cx, nin)?;
                let abi = cx.m.abi.get(&t).copied().unwrap_or(Abi::Full);
                if tail {
                    self.push_gprs(&[0, 1, 2, 3, 4, 5, 6, 7]);
                    self.c.call(f, true);
                    return Ok((Abi::Full, false));
                }
                match abi {
                    Abi::A4x2 | Abi::A4x4 => {
                        self.push_gprs(&[0, 1, 2, 4]);
                        self.c.call(f, false);
                        return Ok((abi, false));
                    }
                    Abi::A5x2 | Abi::A5x4 => {
                        self.push_gprs(&[0, 1, 2, 4]);
                        self.c.i32(nxt.unwrap() as i64);
                        self.c.call(f, false);
                        return Ok((abi, false));
                    }
                    Abi::A9x2 => {
                        self.push_gprs(&[0, 1, 2, 3, 4, 5, 6, 7]);
                        self.c.i32(nxt.unwrap() as i64);
                        self.c.call(f, false);
                        return Ok((abi, false));
                    }
                    Abi::Full | Abi::Resume => {
                        self.push_gprs(&[0, 1, 2, 3, 4, 5, 6, 7]);
                        self.c.call(f, false);
                        return Ok((Abi::Full, false));
                    }
                }
            }
            if let Some(&f) = cx.m.thunk.get(&t) {
                let nin = if self.transparent { 0 } else { self.callsig(cx, t).0 };
                self.sync_x87_out(cx, nin)?;
                self.push_gprs(&[0, 1, 2, 3, 4, 5, 6, 7]);
                self.c.call(f, tail);
                return Ok((Abi::Full, false));
            }
        }
        // Indirect call (target is None) or external direct call
        // PGO-guided monomorphic/bimorphic speculative devirtualization (Ivan Baev LLVM ICP: max 2 hot same-image targets):
        // Unlocks V8 TurboFan / JSC OMG cross-vtable inlining + LICM for small virtual callees!
        if target.is_none() && cx.m.persite_icall && cx.m.ht_bits > 0 && cx.m.obj {
            let ic_list: Vec<(u32, u32)> = cx
                .m
                .ic_targets
                .get(&self.cur)
                .map(|v| {
                    v.iter()
                        .take(2)
                        .filter_map(|&tva| cx.m.index.get(&tva).map(|&fidx| (tva, fidx)))
                        .collect()
                })
                .unwrap_or_default();
            if !ic_list.is_empty() {
                self.sync_x87_out(cx, if self.depth == 0 { 0 } else { 2 })?;
                let bits = cx.m.ht_bits;
                let c = &mut self.c;
                for &(tva, fidx) in &ic_list {
                    c.get(L_T1);
                    c.i32(tva as i32 as i64);
                    c.op(EQ);
                    c.hint(1); // likely hot promoted target
                    c.ops(&[IF, 0x40]);
                    for r in 0..8 {
                        c.get(r);
                    }
                    c.call(fidx, tail);
                    if !tail {
                        for r in (0..8).rev() {
                            c.set(r);
                        }
                        c.set(L_RT);
                    }
                    c.op(ELSE);
                }
                // Fallback: standard 1-probe persite_icall -> x2w_icall
                c.get(L_T1);
                c.i32(2654435761);
                c.op(MUL);
                c.i32(32 - bits as i64);
                c.op(SHR_U);
                c.i32(3);
                c.op(SHL);
                c.tee(L_T0);
                c.load_ht(0);
                c.get(L_T1);
                c.op(EQ);
                c.hint(1);
                c.ops(&[IF, 0x40]);
                for r in 0..8 {
                    c.get(r);
                }
                c.get(L_T0);
                c.load_ht(4);
                c.call_ind(0, 0, tail);
                if tail {
                    c.op(END);
                    c.get(L_T1);
                    for r in 0..8 {
                        c.get(r);
                    }
                    c.call(cx.m.f_icall, true);
                    for _ in 0..ic_list.len() {
                        c.op(END);
                    }
                    return Ok((Abi::Full, false));
                } else {
                    for r in (0..8).rev() {
                        c.set(r);
                    }
                    c.set(L_RT);
                    c.op(ELSE);
                    c.get(L_T1);
                    for r in 0..8 {
                        c.get(r);
                    }
                    c.call(cx.m.f_icall, false);
                    for r in (0..8).rev() {
                        c.set(r);
                    }
                    c.set(L_RT);
                    c.op(END);
                    for _ in 0..ic_list.len() {
                        c.op(END);
                    }
                    return Ok((Abi::Full, true));
                }
            }
        }
        if target.is_none() && cx.m.persite_icall && cx.m.ht_bits > 0 {
            let bits = cx.m.ht_bits;
            if cx.m.obj {
                self.sync_x87_out(cx, if self.depth == 0 { 0 } else { 2 })?;
                let c = &mut self.c;
                c.get(L_T1);
                c.i32(2654435761);
                c.op(MUL);
                c.i32(32 - bits as i64);
                c.op(SHR_U);
                c.i32(3);
                c.op(SHL);
                c.tee(L_T0);
                c.load_ht(0);
                c.get(L_T1);
                c.op(EQ); // empty keys are HT_EMPTY, never a target
                c.hint(1); // 1 = likely 1-probe hit
                c.ops(&[IF, 0x40]);
                for r in 0..8 {
                    c.get(r);
                }
                c.get(L_T0);
                c.load_ht(4);
                c.call_ind(0, 0, tail);
                if tail {
                    c.op(END);
                    c.get(L_T1);
                    for r in 0..8 {
                        c.get(r);
                    }
                    c.call(cx.m.f_icall, true);
                    return Ok((Abi::Full, false));
                } else {
                    for r in (0..8).rev() {
                        c.set(r);
                    }
                    c.set(L_RT);
                    c.op(ELSE);
                    c.get(L_T1);
                    for r in 0..8 {
                        c.get(r);
                    }
                    c.call(cx.m.f_icall, false);
                    for r in (0..8).rev() {
                        c.set(r);
                    }
                    c.set(L_RT);
                    c.op(END);
                    return Ok((Abi::Full, true));
                }
            } else {
                let f_lookup = cx.m.f_lookup;
                let c = &mut self.c;
                c.get(L_T1);
                c.i32(2654435761);
                c.op(MUL);
                c.i32(32 - bits as i64);
                c.op(SHR_U);
                c.i32(3);
                c.op(SHL);
                c.tee(L_T0);
                c.load(32, Some(cx.m.standalone_ht()), false);
                c.get(L_T1);
                c.op(EQ); // empty keys are HT_EMPTY, never a target
                c.hint(1); // 1 = likely 1-probe hit
                c.ops(&[IF, I32]);
                c.get(L_T0);
                c.load(32, Some(cx.m.standalone_ht() + 4), false);
                c.op(ELSE);
                c.get(L_T1);
                c.call(f_lookup, false);
                c.op(END);
                c.set(L_T2);
                self.sync_x87_out(cx, if self.depth == 0 { 0 } else { 2 })?;
                self.push_gprs(&[0, 1, 2, 3, 4, 5, 6, 7]);
                self.c.get(L_T2);
                self.c.call_ind(0, 0, tail);
                return Ok((Abi::Full, false));
            }
        }
        self.sync_x87_out(cx, if self.depth == 0 { 0 } else { 2 })?;
        if let Some(t) = target {
            self.c.i32(t as i64);
        } else {
            self.c.get(L_T1);
        }
        self.push_gprs(&[0, 1, 2, 3, 4, 5, 6, 7]);
        self.c.call(cx.m.f_icall, tail);
        Ok((Abi::Full, false))
    }

    fn emit_call(&mut self, cx: &mut Cx, target: Option<u32>, nxt: u32) -> R<()> {
        if let Some(t) = target {
            if let Some(&mi) = cx.m.math_intr.get(&t) {
                let sig = self.call_x87.get(&self.cur).copied().unwrap_or((0, 0));
                if !cx.m.observe
                    && match mi {
                        MathIntr::Cisqrt | MathIntr::Cicos | MathIntr::Cisin => self.depth >= 1 && sig == (1, 1),
                        MathIntr::Ciatan2 | MathIntr::Cifmod => self.depth >= 2 && sig == (2, 1),
                        MathIntr::Ftol2Sse(_) | MathIntr::Ftol2 => self.depth >= 1 && sig == (1, 0),
                        MathIntr::Floor | MathIntr::Ceil => self.depth < 8 && sig == (0, 1),
                    }
                {
                    match mi {
                        MathIntr::Cisqrt => {
                            let st0 = self.st(0, None)?;
                            // Fast path: FCW == 0x27f && finite st0 >= 0.0 -> single WASM f64.sqrt!
                            // Negative / NaN / +Inf / non-default FCW fall through to the exact callee.
                            let c = &mut self.c;
                            c.gget(cx.m.g_fcw);
                            c.i32(0x27f);
                            c.op(EQ);
                            c.get(st0);
                            c.f64(0.0);
                            c.ops(&[F64_GE, AND]);
                            c.get(st0);
                            c.f64(f64::INFINITY);
                            c.ops(&[F64_LT, AND]);
                            c.hint(1);
                            c.ops(&[IF, 0x40]);
                            c.get(st0);
                            c.op(F64_SQRT);
                            c.set(st0);
                            c.op(ELSE);
                            self.emit_call_slow(cx, Some(t), nxt)?;
                            self.c.op(END);
                            return Ok(());
                        }
                        MathIntr::Cicos | MathIntr::Cisin => {
                            let st0 = self.st(0, None)?;
                            let midx = if matches!(mi, MathIntr::Cicos) { M_COS } else { M_SIN };
                            // Fast path: (FCW & 0x37f) == 0x27f && |st0| < 1e9 (also rejects NaN/Inf)
                            // -> direct imported libm cos/sin without Ctx spill or indirect dispatch.
                            let c = &mut self.c;
                            c.gget(cx.m.g_fcw);
                            c.i32(0x37f);
                            c.op(AND);
                            c.i32(0x27f);
                            c.op(EQ);
                            c.get(st0);
                            c.op(F64_ABS);
                            c.f64(1e9);
                            c.ops(&[F64_LT, AND]);
                            c.hint(1);
                            c.ops(&[IF, 0x40]);
                            c.get(st0);
                            c.call(cx.m.f_math[midx], false);
                            c.set(st0);
                            c.op(ELSE);
                            self.emit_call_slow(cx, Some(t), nxt)?;
                            self.c.op(END);
                            return Ok(());
                        }
                        MathIntr::Ciatan2 => {
                            let (s1, s0) = (self.st(1, None)?, self.st(0, None)?);
                            // Fast path: (FCW & 0x37f) == 0x27f && finite s1, s0 && (s1 != 0 || s0 != 0)
                            // -> direct imported libm atan2(ST(1), ST(0)) (Unicorn verified bit-exact).
                            let c = &mut self.c;
                            c.gget(cx.m.g_fcw);
                            c.i32(0x37f);
                            c.op(AND);
                            c.i32(0x27f);
                            c.op(EQ);
                            c.get(s1);
                            c.op(F64_ABS);
                            c.tee(L_FT0);
                            c.f64(f64::INFINITY);
                            c.ops(&[F64_LT, AND]);
                            c.get(s0);
                            c.op(F64_ABS);
                            c.tee(L_FT1);
                            c.f64(f64::INFINITY);
                            c.ops(&[F64_LT, AND]);
                            c.get(L_FT0);
                            c.get(L_FT1);
                            c.op(F64_ADD);
                            c.f64(0.0);
                            c.ops(&[F64_GT, AND]);
                            c.hint(1);
                            c.ops(&[IF, 0x40]);
                            c.get(s1);
                            c.get(s0);
                            c.call(cx.m.f_math[M_ATAN2], false);
                            c.set(s1);
                            c.op(ELSE);
                            self.emit_call_slow(cx, Some(t), nxt)?;
                            self.c.op(END);
                            return Ok(());
                        }
                        MathIntr::Cifmod => {
                            let (s1, s0) = (self.st(1, None)?, self.st(0, None)?);
                            // Fast path: (FCW & 0x37f) == 0x27f && finite s1, s0 && s0 != 0.0
                            // -> direct imported libm fmod(ST(1), ST(0)) + 0.0 (MSVC normalizes -0.0 -> +0.0).
                            let c = &mut self.c;
                            c.gget(cx.m.g_fcw);
                            c.i32(0x37f);
                            c.op(AND);
                            c.i32(0x27f);
                            c.op(EQ);
                            c.get(s1);
                            c.op(F64_ABS);
                            c.f64(f64::INFINITY);
                            c.ops(&[F64_LT, AND]);
                            c.get(s0);
                            c.op(F64_ABS);
                            c.tee(L_FT0);
                            c.f64(f64::INFINITY);
                            c.ops(&[F64_LT, AND]);
                            c.get(L_FT0);
                            c.f64(0.0);
                            c.ops(&[F64_GT, AND]);
                            c.hint(1);
                            c.ops(&[IF, 0x40]);
                            c.get(s1);
                            c.get(s0);
                            c.call(cx.m.f_math[M_FMOD], false);
                            c.f64(0.0);
                            c.op(F64_ADD);
                            c.set(s1);
                            c.op(ELSE);
                            self.emit_call_slow(cx, Some(t), nxt)?;
                            self.c.op(END);
                            return Ok(());
                        }
                        MathIntr::Ftol2Sse(flag_va) => {
                            let st0 = self.st(0, None)?;
                            // Fast path: [__sse2_available] != 0 -> truncating f64 -> i32 in EAX (exact cvttsd2si).
                            let c = &mut self.c;
                            c.i32(flag_va as i64);
                            c.load(32, None, false);
                            c.hint(1);
                            c.ops(&[IF, 0x40]);
                            // exact cvttsd2si (same as sse.rs:1180): out-of-range / NaN -> 0x8000_0000
                            c.get(st0);
                            c.f64(0.0);
                            c.get(st0);
                            c.f64(-2147483648.0);
                            c.op(F64_GE);
                            c.get(st0);
                            c.f64(2147483648.0);
                            c.ops(&[F64_LT, AND]);
                            c.tee(L_T2);
                            c.ops(&[SELECT, 0xaa]); // i32.trunc_f64_s
                            c.i32(0x8000_0000);
                            c.get(L_T2);
                            c.op(SELECT);
                            c.set(0);
                            c.op(ELSE);
                            self.emit_call_slow(cx, Some(t), nxt)?;
                            self.c.op(END);
                            return Ok(());
                        }
                        MathIntr::Ftol2 => {
                            let st0 = self.st(0, None)?;
                            // Fast path: round-to-nearest FCW && st0 in [-2^63, 2^63)
                            // -> trap-free i64.trunc_sat_f64_s split into EAX (lo32) and EDX (hi32).
                            let c = &mut self.c;
                            c.gget(cx.m.g_fcw);
                            c.i32(0x0c00);
                            c.ops(&[AND, EQZ]);
                            c.get(st0);
                            c.f64(-9223372036854775808.0);
                            c.ops(&[F64_GE, AND]);
                            c.get(st0);
                            c.f64(9223372036854775808.0);
                            c.ops(&[F64_LT, AND]);
                            c.hint(1);
                            c.ops(&[IF, 0x40]);
                            c.get(st0);
                            c.ops(&[0xfc, 0x06]); // i64.trunc_sat_f64_s
                            c.tee(L_Q0);
                            c.op(WRAP);
                            c.set(0);
                            c.get(L_Q0);
                            c.i64(32);
                            c.ops(&[I64_SHR_U, WRAP]);
                            c.set(2);
                            c.op(ELSE);
                            self.emit_call_slow(cx, Some(t), nxt)?;
                            self.c.op(END);
                            return Ok(());
                        }
                        MathIntr::Floor | MathIntr::Ceil => {
                            // Fast path: x87 exceptions masked ((fcw & 0x3f) == 0x3f) && finite f64 arg at [esp]
                            // -> single WASM f64.floor / f64.ceil pushed to ST(0) (exact for both SSE2 & x87 paths).
                            let dst = self.st(0, Some(self.depth + 1))?;
                            let op = if matches!(mi, MathIntr::Floor) { F64_FLOOR } else { F64_CEIL };
                            let c = &mut self.c;
                            let g = c.g;
                            c.get(4);
                            c.gmem_off(F64_LOAD, g);
                            c.tee(dst);
                            c.op(F64_ABS);
                            c.f64(f64::INFINITY);
                            c.op(F64_LT);
                            c.gget(cx.m.g_fcw);
                            c.i32(0x3f);
                            c.op(AND);
                            c.i32(0x3f);
                            c.ops(&[EQ, AND]);
                            c.hint(1);
                            c.ops(&[IF, 0x40]);
                            c.get(dst);
                            c.op(op);
                            c.set(dst);
                            c.op(ELSE);
                            self.emit_call_slow(cx, Some(t), nxt)?;
                            self.c.op(END);
                            return Ok(());
                        }
                    }
                }
            }
        }
        self.emit_call_slow(cx, target, nxt)
    }

    fn emit_call_slow(&mut self, cx: &mut Cx, target: Option<u32>, nxt: u32) -> R<()> {
        let skip_xmm = target.map_or(false, |t| cx.m.no_sse.contains(&t) && cx.m.index.contains_key(&t));
        if let Some(t) = target {
            let snips = Arc::clone(&cx.m.snippets);
            if let Some(s) = snips.get(&t) {
                let (nin, nout) = self.call_x87.get(&self.cur).copied().unwrap_or((0, 0));
                let x87_ok = if s.x87_max == 0 && s.x87_nout == 0 {
                    nin == 0 && nout == 0
                } else {
                    nin == 0
                        && nout == s.x87_nout
                        && ((!s.x87_depth0_only && self.depth + s.x87_max <= 8)
                            || (s.x87_depth0_only && self.depth == 0 && s.x87_max <= 8))
                };
                if x87_ok {
                    let skip_ret_slot = cx.m.superopt && cx.m.fast_nan && !s.check_ret && !s.reads_ret;
                    let skip_esp = skip_ret_slot && !s.uses_esp && s.imm == 0;
                    if !skip_esp {
                        let c = &mut self.c;
                        c.get(4);
                        c.i32(4);
                        c.op(SUB);
                        if skip_ret_slot {
                            c.set(4);
                        } else {
                            c.tee(4);
                            c.i32(nxt as i64);
                            c.stg(32);
                        }
                    }
                    self.emit_inlined(cx, s, nxt, skip_esp);
                    self.inlined += 1;
                    return Ok(());
                }
            }
        }
        let c = &mut self.c;
        c.get(4);
        c.i32(4);
        c.op(SUB);
        c.tee(4);
        c.i32(nxt as i64);
        c.stg(32);
        let (abi, unpacked) = self.call_to(cx, target, false, Some(nxt))?;
        let (nin, nout) = self.call_x87.get(&self.cur).copied().unwrap_or((0, 0));
        if nout != 0 {
            let l = self.st(0, Some(self.depth - nin + nout))?;
            self.st_gget(cx, cx.m.g_st0);
            self.c.set(l);
        }
        match abi {
            Abi::A4x2 | Abi::A5x2 | Abi::A9x2 => {
                self.c.set(4);
                self.c.set(0);
            }
            Abi::A4x4 | Abi::A5x4 => {
                self.c.set(4);
                self.c.set(2);
                self.c.set(1);
                self.c.set(0);
            }
            Abi::Full | Abi::Resume => {
                if !unpacked {
                    for r in (0..8).rev() {
                        self.c.set(r);
                    }
                    self.c.tee(L_RT);
                } else {
                    self.c.get(L_RT);
                }
                self.c.i32(nxt as i64);
                if cx.m.obj {
                    self.c.op(NE);
                    self.c.hint(0);
                    self.c.ops(&[IF, 0x40]);
                    if self.has_sse && skip_xmm {
                        let fm = self.xmm_dirty_at_call.get(&self.cur).copied().unwrap_or_else(|| self.xw.iter().fold(0u8, |a, &r| a | (1u8 << r)));
                        self.xmm_flush_mask(cx, fm);
                    }
                    self.c.gget(cx.m.g_ctx);
                    self.c.i32(self.cur as i64);
                    self.c.call(cx.m.f_retslow, false);
                    self.c.get(L_RT);
                    for r in 0..8 {
                        self.c.get(r);
                    }
                    self.c.ops(&[RETURN, END]);
                } else {
                    self.c.op(NE);
                    self.c.hint(0); // 0 = unlikely return-address mismatch
                    self.c.ops(&[IF, 0x40, UNREACHABLE, END]);
                }
            }
        }
        if cx.m.observe {
            for f in FLAGS6 {
                self.c.i32((XB + 128) as i64);
                self.c.load(32, Some((flag_local(f) - L_CF) * 4), false);
                self.c.set(flag_local(f));
            }
        }
        if self.has_sse && !skip_xmm {
            let lm = self.xmm_live_after_call.get(&self.cur).copied().unwrap_or_else(|| self.xu.iter().fold(0u8, |a, &r| a | (1u8 << r)));
            self.xmm_load_mask(cx, lm);
            if self.xmm_scalar_guard != 0 {
                self.c.i32(0);
                self.c.set(L_XDIRTY);
                self.xmm_dirty_marked = 0;
            }
        }
        Ok(())
    }

    /// A direct call replaced by its callee's snippet: [esp] already holds `nxt` unless `skip_esp`/fast-leaf elided it.
    fn emit_inlined(&mut self, cx: &mut Cx, s: &Snippet, nxt: u32, skip_esp: bool) {
        s.splice_shifted(&mut self.c, self.depth as u32);
        if skip_esp {
            return;
        }
        let c = &mut self.c;
        if s.check_ret {
            c.get(4);
            c.ld(32);
            c.set(L_RT);
        }
        c.get(4);
        c.i32(4 + s.imm);
        c.op(ADD);
        c.set(4);
        if s.check_ret {
            c.get(L_RT);
            c.i32(nxt as i64);
            c.op(NE);
            c.hint(0);
            c.ops(&[IF, 0x40]);
            if cx.m.obj {
                if self.has_sse {
                    let fm = self.xmm_dirty_at_call.get(&self.cur).copied().unwrap_or_else(|| self.xw.iter().fold(0u8, |a, &r| a | (1u8 << r)));
                    self.xmm_flush_mask(cx, fm);
                }
                let c = &mut self.c;
                c.gget(cx.m.g_ctx);
                c.i32(self.cur as i64);
                c.call(cx.m.f_retslow, false);
                c.get(L_RT);
                for r in 0..8 {
                    c.get(r);
                }
                c.ops(&[RETURN]);
            } else {
                c.op(UNREACHABLE);
            }
            self.c.op(END);
        }
    }

    /// Prove whether a leaf snippet can touch `[entry_esp]` (the return-address slot) or uses `ESP`.
    /// Tracks exact relative `ESP` offset across the CFG so `push`/`pop` shifts and `[esp+disp]`
    /// aliases of `[entry_esp]` are handled soundly.
    fn snippet_stack_safety(&self) -> (bool, bool, bool) {
        let nn = self.nodes.len();
        let mut esp_in: Vec<Option<Option<i32>>> = vec![None; nn];
        esp_in[self.rpo_list[0]] = Some(Some(0));
        let mut changed = true;
        let mut iters = 0;
        while changed && iters < 32 {
            changed = false;
            iters += 1;
            for &n in &self.rpo_list {
                let Some(mut eo) = esp_in[n] else { continue };
                for i in &self.nodes[n].insns {
                    match i.mn {
                        M::Ret => {}
                        M::Push => {
                            let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                            eo = eo.and_then(|v| v.checked_sub(sz));
                        }
                        M::Pop => {
                            let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                            eo = eo.and_then(|v| v.checked_add(sz));
                        }
                        _ if i.gpr_w & (1 << 4) != 0 => {
                            eo = None;
                        }
                        _ => {}
                    }
                }
                for &s in &self.nodes[n].succ {
                    let merged = match esp_in[s] {
                        None => Some(eo),
                        Some(prev) if prev == eo => Some(prev),
                        Some(_) => Some(None),
                    };
                    if merged != esp_in[s] {
                        esp_in[s] = merged;
                        changed = true;
                    }
                }
            }
        }
        if changed {
            return (true, true, true);
        }

        let mut has_stack_store = false;
        let mut reads_ret = false;
        let mut uses_esp = false;
        for &n in &self.rpo_list {
            let mut eo = esp_in[n].unwrap_or(None);
            for i in &self.nodes[n].insns {
                if i.mn == M::Ret {
                    continue;
                }
                let mut mem_uses_esp = false;
                for (oi, o) in i.ops.iter().enumerate() {
                    if o.t == OT::Mem {
                        let m = o.mem;
                        let touches_esp = m.base == 4 || m.index == 4;
                        let touches_ebp = m.base == 5 || m.index == 5;
                        if touches_esp {
                            uses_esp = true;
                            mem_uses_esp = true;
                        }
                        if i.mn == M::Lea && (touches_esp || touches_ebp) {
                            reads_ret = true;
                            has_stack_store = true;
                        }
                        if m.base == 4 {
                            let sz = if o.size > 0 { o.size as i64 } else { 16 };
                            let safe_from_ret = m.index == RNONE
                                && eo.is_some_and(|base_off| {
                                    let lo = (base_off as i64).saturating_add(m.disp);
                                    let hi = lo.saturating_add(sz);
                                    lo >= 4 || hi <= 0
                                });
                            if !safe_from_ret {
                                reads_ret = true;
                            }
                        } else if m.index == 4 || touches_ebp {
                            reads_ret = true;
                        }
                        let is_mem_write = (oi == 0
                            && !matches!(i.mn, M::Cmp | M::Test | M::Bt | M::Lea | M::Jmp | M::Call | M::Push))
                            || i.mn == M::Xchg
                            || self.x87s.get(&i.address).is_some_and(|xs| matches!(xs.op, XOp::StM(_) | XOp::FnstswM | XOp::Fnstcw));
                        if is_mem_write && (touches_esp || touches_ebp) {
                            has_stack_store = true;
                        }
                    }
                }
                if (i.gpr_r | i.gpr_w) & (1 << 4) != 0 {
                    uses_esp = true;
                    match i.mn {
                        M::Push => {
                            let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                            if !eo.is_some_and(|v| v <= 0) {
                                has_stack_store = true;
                                reads_ret = true;
                            }
                            eo = eo.and_then(|v| v.checked_sub(sz));
                        }
                        M::Pop => {
                            let sz = i.ops.first().map(|o| if o.size == 2 { 2 } else { 4 }).unwrap_or(4);
                            if !eo.is_some_and(|v| v + sz <= 0) {
                                reads_ret = true;
                            }
                            eo = eo.and_then(|v| v.checked_add(sz));
                        }
                        _ => {
                            if !mem_uses_esp || (i.gpr_w & (1 << 4) != 0) {
                                reads_ret = true;
                                has_stack_store = true;
                            }
                            if i.gpr_w & (1 << 4) != 0 {
                                eo = None;
                            }
                        }
                    }
                }
            }
        }
        (has_stack_store, reads_ret, uses_esp)
    }

    /// The analyzed leaf function as a splicable body: every `ret` branches to the end, ESP still at entry.
    pub fn emit_snippet(&mut self, cx: &mut Cx, imm: i64) -> R<Snippet> {
        self.c = Code::new(cx.m.g);
        if cx.m.obj {
            self.c.rel = Some(vec![]);
        }
        self.in_snippet = true;
        self.xmm_sets(cx);
        let xmm_rd = self.xmm_entry_load;
        let mut xmm_wr = 0u8;
        for &r in &self.xw {
            xmm_wr |= 1u8 << r;
        }
        let (has_stack_store, reads_ret, uses_esp) = self.snippet_stack_safety();
        let check_ret = if cx.m.superopt && cx.m.fast_nan { has_stack_store } else { self.has_store };
        let nout = self.sig.1;
        self.depth = 0;
        self.dispatch = false;
        self.emitted_top = false;
        self.shared_ret = Some((imm, nout));
        self.shared_ret_xmm = Some(0);
        self.ctx.clear();
        self.c.ops(&[BLOCK, 0x40]);
        self.ctx.push(CE::Ret(imm, nout));
        let r = self.rpo_list[0];
        self.emit_tree(cx, r)?;
        self.ctx.pop();
        self.in_snippet = false;
        self.c.ops(&[UNREACHABLE, END]);
        let c = std::mem::replace(&mut self.c, Code::new(cx.m.g));
        Ok(Snippet::from_code(c, imm, check_ret, reads_ret, uses_esp, xmm_rd, xmm_wr, self.emitted_top, nout))
    }

    fn ret_seq(&mut self, cx: &Cx, imm: i64, flush_mask: Option<u8>) -> R<()> {
        if cx.m.observe {
            self.snapshot()?;
        }
        if self.has_sse {
            let fm = flush_mask.unwrap_or_else(|| {
                self.xmm_dirty_at_ret
                    .get(&self.cur)
                    .copied()
                    .unwrap_or_else(|| self.xw.iter().fold(0u8, |a, &r| a | (1u8 << r)))
            });
            self.xmm_flush_mask(cx, fm);
        }
        let abi = self.abi;
        if matches!(abi, Abi::Full | Abi::Resume) {
            self.c.get(4);
            self.c.ld(32);
            self.c.get(4);
            self.c.i32(4 + imm);
            self.c.op(ADD);
            self.c.set(4);
            if !self.transparent && self.depth >= 1 {
                let l = self.st(0, None)?;
                self.c.get(l);
                self.st_gset(cx, cx.m.g_st0);
            }
            for r in 0..8 {
                self.c.get(r);
            }
            self.c.op(RETURN);
            return Ok(());
        }
        if matches!(abi, Abi::A5x2 | Abi::A5x4 | Abi::A9x2) {
            self.c.get(4);
            self.c.ld(32);
            self.c.tee(L_RT);
            self.c.get(L_EXPRET);
            self.c.op(NE);
            self.c.hint(0);
            self.c.ops(&[IF, 0x40]);
            if cx.m.use_eh {
                self.c.get(L_RT);
                for r in 0..8u32 {
                    if r == 4 {
                        self.c.get(4);
                        self.c.i32(4 + imm);
                        self.c.op(ADD);
                    } else if abi.has_param(r) {
                        self.c.get(r);
                    } else {
                        self.c.i32(0);
                    }
                }
                self.c.throw(cx.m.t_unwind);
            } else {
                self.c.op(UNREACHABLE);
            }
            self.c.op(END);
        }
        self.c.get(4);
        self.c.i32(4 + imm);
        self.c.op(ADD);
        self.c.set(4);
        if !self.transparent && self.depth >= 1 {
            let l = self.st(0, None)?;
            self.c.get(l);
            self.c.gset(cx.m.g_st0);
        }
        if matches!(abi, Abi::A4x2 | Abi::A5x2 | Abi::A9x2) {
            self.c.get(0);
            self.c.get(4);
        } else {
            self.c.get(0);
            self.c.get(1);
            self.c.get(2);
            self.c.get(4);
        }
        self.c.op(RETURN);
        Ok(())
    }

    fn emit_insn(&mut self, cx: &mut Cx, i: &Ins, products: &Products) -> R<()> {
        if let Some(xs) = self.x87s.get(&i.address).copied() {
            return self.x87_emit(cx, i, xs, products);
        }
        if crate::sse::is_sse(i) && !i.is_string() {
            return self.sse_emit(cx, i);
        }
        let ops = &i.ops;
        let m = i.mn;
        let p = self.prod.get(&i.address).copied();
        let up = self.used(p);
        if p.is_some() && !up && self.ps[p.unwrap()].kind == PK::Sub && m == M::Cmp {
            return Ok(());
        }
        if p.is_some() && !up && m == M::Test {
            return Ok(());
        }
        let a = i.address;
        if let Some(kind) = string_kind(i) {
            return self.string(i, kind, string_w(i), p);
        }
        if let Some((kind, opc)) = is_alu(m) {
            let (d, s) = (ops[0], ops[1]);
            let w = d.size as u32 * 8;
            if p.is_some() && (m == M::Cmp || m == M::Test) {
                let pid = p.unwrap();
                if m == M::Test && s.t == OT::Reg && d.t == OT::Reg && s.reg == d.reg {
                    self.rd(cx, &d, None)?;
                    self.c.set(L_FR);
                    return self.spill(pid);
                }
                if m == M::Cmp && self.ps[pid].mat == CF && !self.needs_fr(pid) {
                    self.rd(cx, &d, None)?;
                    self.c.tee(L_FA);
                    self.rd(cx, &s, Some(w))?;
                    self.c.tee(L_FB);
                    self.c.op(LT_U);
                    self.c.set(L_CF);
                    return Ok(());
                }
                if cx.m.superopt && m == M::Test {
                    self.rd(cx, &d, None)?;
                    self.rd(cx, &s, Some(w))?;
                    self.c.op(AND);
                    self.c.mask(w);
                    self.c.set(L_FR);
                    return self.spill(pid);
                }
                self.rd(cx, &d, None)?;
                self.c.set(L_FA);
                self.rd(cx, &s, Some(w))?;
                self.c.set(L_FB);
                if kind == PK::Logic || self.needs_fr(pid) {
                    self.c.get(L_FA);
                    self.c.get(L_FB);
                    self.c.op(opc);
                    self.c.mask(w);
                    self.c.set(L_FR);
                }
                return self.spill(pid);
            }
            if m == M::Xor && s.t == OT::Reg && d.t == OT::Reg && s.reg == d.reg {
                self.c.i32(0);
                if up {
                    self.c.tee(L_FR);
                }
                self.wr_reg(d.reg)?;
                if up {
                    self.spill(p.unwrap())?;
                }
                return Ok(());
            }
            if matches!(m, M::Or | M::And) && s.t == OT::Reg && d.t == OT::Reg && s.reg == d.reg {
                if up {
                    self.rd(cx, &d, None)?;
                    self.c.set(L_FR);
                    self.spill(p.unwrap())?;
                }
                return Ok(());
            }
            if m == M::Sbb && s.t == OT::Reg && d.t == OT::Reg && s.reg == d.reg && w == 32 && !up {
                let pc = self.cons.get(&a).copied().flatten();
                self.c.i32(0);
                self.flag(pc, CF)?;
                self.c.op(SUB);
                return self.wr_reg(d.reg);
            }
            if matches!(kind, PK::Adc | PK::Sbb) {
                let pc = self.cons.get(&a).copied().flatten();
                self.flag(pc, CF)?;
                self.c.set(L_FC);
            }
            let mem = d.t == OT::Mem;
            if mem && i.lock {
                self.addr(cx, &d.mem, true)?;
                self.c.set(L_EA);
                self.rd(cx, &s, Some(w))?;
                self.c.set(L_FB);
                if matches!(kind, PK::Adc | PK::Sbb) {
                    // LOCK ADC/SBB [mem], src via atomic CAS loop.
                    self.c.get(L_EA);
                    self.c.ld(w);
                    self.c.set(L_FA);
                    self.c.ops(&[LOOP, 0x40]);
                    self.c.get(L_FA);
                    self.c.get(L_FB);
                    self.c.op(opc);
                    self.c.get(L_FC);
                    self.c.op(opc);
                    self.c.mask(w);
                    self.c.set(L_FR);
                    self.emit_atomic_cmpxchg(w, L_EA, L_FA, L_FR);
                    self.c.tee(L_T1);
                    self.c.get(L_FA);
                    self.c.op(NE);
                    self.c.get(L_T1);
                    self.c.set(L_FA);
                    self.c.br(0, true);
                    self.c.op(END);
                    if up {
                        self.spill(p.unwrap())?;
                    }
                    return Ok(());
                }
                let rmw_op = match m {
                    M::Add => ATOMIC_RMW_ADD,
                    M::Sub => ATOMIC_RMW_SUB,
                    M::And => ATOMIC_RMW_AND,
                    M::Or => ATOMIC_RMW_OR,
                    _ => ATOMIC_RMW_XOR,
                };
                self.emit_atomic_rmw(w, rmw_op, Some(opc), L_EA, L_FB);
                if up {
                    self.c.tee(L_FA);
                    self.c.get(L_FB);
                    self.c.op(opc);
                    self.c.mask(w);
                    self.c.set(L_FR);
                    self.spill(p.unwrap())?;
                } else {
                    self.c.op(DROP);
                }
                return Ok(());
            }
            let mut mem_off = self.c.g;
            if mem {
                let d_off = self.addr_fold(cx, &d.mem, true, cx.m.superopt)?;
                mem_off = self.c.g + d_off;
                self.c.tee(L_EA);
                self.c.get(L_EA);
                self.c.load(w, Some(mem_off), false);
            } else {
                self.rd(cx, &d, None)?;
            }
            let save_fab = up && (!cx.m.superopt || self.needs_fab(p.unwrap()));
            if save_fab {
                self.c.tee(L_FA);
            }
            self.rd(cx, &s, Some(w))?;
            if save_fab {
                self.c.tee(L_FB);
            }
            self.c.op(opc);
            if matches!(kind, PK::Adc | PK::Sbb) {
                self.c.get(L_FC);
                self.c.op(opc);
            }
            self.c.mask(w);
            if up {
                self.c.tee(L_FR);
            }
            if mem {
                self.c.store(w, Some(mem_off));
            } else {
                self.wr_reg(d.reg)?;
            }
            if up {
                self.spill(p.unwrap())?;
            }
            return Ok(());
        }
        match m {
            M::Inc | M::Dec | M::Neg | M::Not => {
                let d = ops[0];
                let w = d.size as u32 * 8;
                let mem = d.t == OT::Mem;
                if mem && i.lock {
                    self.addr(cx, &d.mem, true)?;
                    self.c.set(L_EA);
                    if m == M::Not {
                        self.c.i32(mask_of(w) as i64);
                        self.c.set(L_T2);
                        self.emit_atomic_rmw(w, ATOMIC_RMW_XOR, Some(XOR), L_EA, L_T2);
                        self.c.op(DROP);
                        return Ok(());
                    }
                    if m == M::Neg {
                        self.c.i32(0);
                        self.c.set(L_FA);
                        self.c.get(L_EA);
                        self.c.ld(w);
                        self.c.set(L_FB);
                        self.c.ops(&[LOOP, 0x40]);
                        self.c.i32(0);
                        self.c.get(L_FB);
                        self.c.op(SUB);
                        self.c.mask(w);
                        self.c.set(L_FR);
                        self.emit_atomic_cmpxchg(w, L_EA, L_FB, L_FR);
                        self.c.tee(L_T1);
                        self.c.get(L_FB);
                        self.c.op(NE);
                        self.c.get(L_T1);
                        self.c.set(L_FB);
                        self.c.br(0, true);
                        self.c.op(END);
                        if up {
                            self.spill(p.unwrap())?;
                        }
                        return Ok(());
                    }
                    // LOCK INC / LOCK DEC [mem]
                    self.c.i32(1);
                    self.c.set(L_FB);
                    let (rmw_op, opc) = if m == M::Inc { (ATOMIC_RMW_ADD, ADD) } else { (ATOMIC_RMW_SUB, SUB) };
                    self.emit_atomic_rmw(w, rmw_op, Some(opc), L_EA, L_FB);
                    if up {
                        self.c.tee(L_FA);
                        self.c.i32(1);
                        self.c.op(opc);
                        self.c.mask(w);
                        self.c.set(L_FR);
                        self.spill(p.unwrap())?;
                    } else {
                        self.c.op(DROP);
                    }
                    return Ok(());
                }
                let mut mem_off = self.c.g;
                if mem {
                    let d_off = self.addr_fold(cx, &d.mem, true, cx.m.superopt)?;
                    mem_off = self.c.g + d_off;
                    self.c.tee(L_EA);
                    self.c.get(L_EA);
                    self.c.load(w, Some(mem_off), false);
                } else {
                    self.rd(cx, &d, None)?;
                }
                let save_fab = up && (!cx.m.superopt || self.needs_fab(p.unwrap()));
                let c = &mut self.c;
                if m == M::Neg {
                    c.set(L_FB);
                    c.i32(0);
                    c.tee(L_FA);
                    c.get(L_FB);
                    c.op(SUB);
                } else if m == M::Not {
                    c.i32(mask_of(w) as i64);
                    c.op(XOR);
                } else {
                    if save_fab {
                        c.tee(L_FA);
                    }
                    c.i32(1);
                    if save_fab {
                        c.tee(L_FB);
                    }
                    c.op(if m == M::Inc { ADD } else { SUB });
                }
                c.mask(w);
                if up {
                    c.tee(L_FR);
                }
                if mem {
                    self.c.store(w, Some(mem_off));
                } else {
                    self.wr_reg(d.reg)?;
                }
                if up {
                    self.spill(p.unwrap())?;
                }
                Ok(())
            }
            M::Mov => {
                let (d, s) = (ops[0], ops[1]);
                if d.t == OT::Reg && s.t == OT::Reg && d.reg == s.reg {
                    return Ok(());
                }
                let w = d.size as u32 * 8;
                self.wr(cx, &d, None, &mut |me, cx| me.rd(cx, &s, Some(w)))
            }
            M::Movzx | M::Movsx => {
                let (d, s) = (ops[0], ops[1]);
                let (sw, dw) = (s.size as u32 * 8, d.size as u32 * 8);
                self.wr(cx, &d, None, &mut |me, cx| {
                    me.rd(cx, &s, Some(sw))?;
                    if m == M::Movsx {
                        me.c.sx(sw);
                        me.c.mask(dw);
                    }
                    Ok(())
                })
            }
            M::Lea => {
                let (d, s) = (ops[0], ops[1]);
                if d.size == 4 && s.mem.base == d.reg && s.mem.index == RNONE && s.mem.disp == 0 {
                    return Ok(());
                }
                let dw = d.size as u32 * 8;
                self.wr(cx, &d, None, &mut |me, cx| {
                    me.addr(cx, &s.mem, false)?;
                    me.c.mask(dw);
                    Ok(())
                })
            }
            M::Push => self.push_val(cx, &ops[0]),
            M::Pop => {
                let c = &mut self.c;
                c.get(4);
                c.ld(32);
                c.set(L_T0);
                c.get(4);
                c.i32(4);
                c.op(ADD);
                c.set(4);
                let o = ops[0];
                self.stk_in_pop = true;
                let res = self.wr(cx, &o, None, &mut |me, _| {
                    me.c.get(L_T0);
                    Ok(())
                });
                self.stk_in_pop = false;
                res
            }
            M::Leave => {
                let c = &mut self.c;
                c.get(5);
                c.tee(4);
                c.ld(32);
                c.set(5);
                c.get(4);
                c.i32(4);
                c.op(ADD);
                c.set(4);
                Ok(())
            }
            M::Nop | M::Prefetchnta | M::Prefetcht0 | M::Prefetcht1 | M::Prefetcht2 => Ok(()),
            M::Lfence | M::Mfence | M::Sfence | M::Pause => {
                self.c.atomic_fence();
                Ok(())
            }
            M::Cld | M::Std => {
                if self.has_std && self.df_unknown {
                    self.c.i32(if m == M::Std { 1 } else { 0 });
                    self.c.set(L_DF);
                }
                Ok(())
            }
            _ if matches!(i.cls, Cls::Setcc(_)) => {
                let o = ops[0];
                self.wr(cx, &o, Some(8), &mut |me, _| me.cond_of(i, true))
            }
            _ if matches!(i.cls, Cls::Cmov(_)) => {
                let (d, s) = (ops[0], ops[1]);
                let w = d.size as u32 * 8;
                self.wr(cx, &d, None, &mut |me, cx| {
                    me.rd(cx, &s, Some(w))?;
                    me.rd(cx, &d, Some(w))?;
                    me.cond_of(i, false)?;
                    me.c.op(SELECT);
                    Ok(())
                })
            }
            _ if shift_kind(m).is_some() => self.shift(cx, i, p, up),
            M::Rcl | M::Rcr => self.rc1(cx, i, p, up),
            M::Shld | M::Shrd => {
                let (d, s, n) = (ops[0], ops[1], ops[2]);
                if d.size != 4 {
                    return bad(format!("{}16", i.name()));
                }
                let mem = d.t == OT::Mem;
                if n.t == OT::Imm {
                    self.c.i32(n.imm & 31);
                } else {
                    self.rd_reg(9)?;
                    self.c.i32(31);
                    self.c.op(AND);
                }
                self.c.set(L_T2);
                if mem {
                    self.addr(cx, &d.mem, true)?;
                    self.c.tee(L_EA);
                    self.c.get(L_EA);
                    self.c.ld(32);
                } else {
                    self.rd(cx, &d, None)?;
                }
                let shld = m == M::Shld;
                let c = &mut self.c;
                c.set(L_FA);
                c.get(L_FA);
                c.get(L_T2);
                c.op(if shld { SHL } else { SHR_U });
                self.rd(cx, &s, None)?;
                let c = &mut self.c;
                c.i32(32);
                c.get(L_T2);
                c.op(SUB);
                c.op(if shld { SHR_U } else { SHL });
                c.op(OR);
                c.get(L_FA);
                c.get(L_T2);
                c.op(SELECT);
                if up {
                    c.tee(L_FR);
                    self.shift_flags(m, p.unwrap(), L_T2)?;
                }
                if mem {
                    self.c.stg(32);
                } else {
                    self.wr_reg(d.reg)?;
                }
                Ok(())
            }
            M::Mul | M::Imul => self.mul(cx, i, p, up),
            M::Div | M::Idiv => self.div(cx, i),
            M::Cdq => {
                let c = &mut self.c;
                c.get(0);
                c.i32(31);
                c.op(SHR_S);
                c.set(2);
                Ok(())
            }
            M::Cwde => {
                let c = &mut self.c;
                c.get(0);
                c.op(EXT16S);
                c.set(0);
                Ok(())
            }
            M::Cbw => {
                self.c.get(0);
                self.c.op(EXT8S);
                self.c.mask(16);
                self.wr_reg(16)
            }
            M::Cwd => {
                let c = &mut self.c;
                c.get(0);
                c.op(EXT16S);
                c.i32(31);
                c.op(SHR_S);
                c.mask(16);
                self.wr_reg(18)
            }
            M::Xchg => {
                let (mut d, mut s) = (ops[0], ops[1]);
                let w = d.size as u32 * 8;
                if d.t == OT::Reg && s.t == OT::Reg && d.reg == s.reg {
                    return Ok(());
                }
                if d.t == OT::Mem {
                    std::mem::swap(&mut d, &mut s);
                }
                self.rd(cx, &d, Some(w))?;
                self.c.set(L_T2);
                if s.t == OT::Mem {
                    // x86 XCHG with a memory operand always asserts LOCK implicitly.
                    self.addr(cx, &s.mem, true)?;
                    self.c.set(L_EA);
                    self.emit_atomic_rmw(w, ATOMIC_RMW_XCHG, None, L_EA, L_T2);
                    self.wr_reg(d.reg)?;
                } else {
                    self.rd(cx, &s, Some(w))?;
                    self.wr_reg(d.reg)?;
                    self.c.get(L_T2);
                    self.wr_reg(s.reg)?;
                }
                Ok(())
            }
            M::Bt | M::Bts | M::Btr | M::Btc => self.bt(cx, i, p, up),
            M::Bsf | M::Bsr => {
                let (d, s) = (ops[0], ops[1]);
                if d.size != 4 {
                    return bad(format!("{}16", i.name()));
                }
                self.rd(cx, &s, None)?;
                let c = &mut self.c;
                c.tee(L_FR);
                c.op(if m == M::Bsf { CTZ } else { CLZ });
                if m == M::Bsr {
                    c.set(L_T2);
                    c.i32(31);
                    c.get(L_T2);
                    c.op(SUB);
                }
                self.rd(cx, &d, None)?;
                self.c.get(L_FR);
                self.c.op(SELECT);
                self.wr_reg(d.reg)?;
                if up {
                    self.spill(p.unwrap())?;
                }
                Ok(())
            }
            M::Bswap => {
                let r = ops[0].reg as u32;
                let c = &mut self.c;
                c.get(r);
                c.i32(8);
                c.op(ROTR);
                c.i32(0xff00ff00);
                c.op(AND);
                c.get(r);
                c.i32(8);
                c.op(ROTL);
                c.i32(0x00ff00ff);
                c.ops(&[AND, OR]);
                c.set(r);
                Ok(())
            }
            M::Sahf => {
                self.rd_reg(12)?; // ah
                self.c.set(L_FA);
                if up {
                    self.spill(p.unwrap())?;
                }
                Ok(())
            }
            M::Lahf => {
                let pc = self.cons.get(&a).copied().flatten();
                self.flag(pc, SF)?;
                self.c.i32(7);
                self.c.op(SHL);
                self.flag(pc, ZF)?;
                self.c.i32(6);
                self.c.ops(&[SHL, OR]);
                self.flag(pc, AF)?;
                self.c.i32(4);
                self.c.ops(&[SHL, OR]);
                self.flag(pc, PF)?;
                self.c.i32(2);
                self.c.ops(&[SHL, OR]);
                self.flag(pc, CF)?;
                self.c.op(OR);
                self.c.i32(2);
                self.c.op(OR);
                self.wr_reg(12)
            }
            M::Stc | M::Clc | M::Cmc => {
                if m == M::Cmc {
                    let pc = self.cons.get(&a).copied().flatten();
                    self.flag(pc, CF)?;
                    self.c.op(EQZ);
                } else {
                    self.c.i32(if m == M::Stc { 1 } else { 0 });
                }
                self.c.set(L_FA);
                if up {
                    self.spill(p.unwrap())?;
                }
                Ok(())
            }
            M::Xadd => {
                let (d, s) = (ops[0], ops[1]);
                let w = d.size as u32 * 8;
                let mem = d.t == OT::Mem;
                if mem && i.lock {
                    self.addr(cx, &d.mem, true)?;
                    self.c.set(L_EA);
                    self.rd(cx, &s, Some(w))?;
                    self.c.set(L_FB);
                    self.emit_atomic_rmw(w, ATOMIC_RMW_ADD, Some(ADD), L_EA, L_FB);
                    self.c.tee(L_FA);
                    self.wr_reg(s.reg)?;
                    if up {
                        self.c.get(L_FA);
                        self.c.get(L_FB);
                        self.c.op(ADD);
                        self.c.mask(w);
                        self.c.set(L_FR);
                        self.spill(p.unwrap())?;
                    }
                    return Ok(());
                }
                if mem {
                    self.addr(cx, &d.mem, true)?;
                    self.c.tee(L_EA);
                    self.c.ld(w);
                } else {
                    self.rd(cx, &d, None)?;
                }
                self.c.set(L_FA);
                self.rd(cx, &s, Some(w))?;
                self.c.set(L_FB);
                self.c.get(L_FA);
                self.wr_reg(s.reg)?;
                let c = &mut self.c;
                c.get(L_FA);
                c.get(L_FB);
                c.op(ADD);
                c.mask(w);
                c.set(L_FR);
                if mem {
                    c.get(L_EA);
                    c.get(L_FR);
                    c.stg(w);
                } else {
                    c.get(L_FR);
                    self.wr_reg(d.reg)?;
                }
                if up {
                    self.spill(p.unwrap())?;
                }
                Ok(())
            }
            M::Cmpxchg => {
                let (d, s) = (ops[0], ops[1]);
                let w = d.size as u32 * 8;
                let acc = match w {
                    8 => 8u8,
                    16 => 16,
                    _ => 0,
                };
                let mem = d.t == OT::Mem;
                if mem && i.lock {
                    self.addr(cx, &d.mem, true)?;
                    self.c.set(L_EA);
                    self.rd_reg(acc)?;
                    self.c.set(L_FA);
                    self.rd(cx, &s, Some(w))?;
                    self.c.set(L_T2);
                    self.emit_atomic_cmpxchg(w, L_EA, L_FA, L_T2);
                    self.c.set(L_FB);
                    let c = &mut self.c;
                    c.get(L_FA);
                    c.get(L_FB);
                    c.op(SUB);
                    c.mask(w);
                    c.set(L_FR);
                    c.get(L_FA);
                    c.get(L_FB);
                    c.get(L_FR);
                    c.ops(&[EQZ, SELECT]);
                    self.wr_reg(acc)?;
                    if up {
                        self.spill(p.unwrap())?;
                    }
                    return Ok(());
                }
                if mem {
                    self.addr(cx, &d.mem, true)?;
                    self.c.tee(L_EA);
                    self.c.ld(w);
                } else {
                    self.rd(cx, &d, None)?;
                }
                self.c.set(L_FB);
                self.rd_reg(acc)?;
                let c = &mut self.c;
                c.set(L_FA);
                c.get(L_FA);
                c.get(L_FB);
                c.op(SUB);
                c.mask(w);
                c.set(L_FR);
                if mem {
                    self.c.get(L_EA);
                    self.rd(cx, &s, Some(w))?;
                    let c = &mut self.c;
                    c.get(L_FB);
                    c.get(L_FR);
                    c.ops(&[EQZ, SELECT]);
                    c.stg(w);
                } else {
                    self.rd(cx, &s, Some(w))?;
                    let c = &mut self.c;
                    c.get(L_FB);
                    c.get(L_FR);
                    c.ops(&[EQZ, SELECT]);
                    self.wr_reg(d.reg)?;
                }
                // cmpxchg eax,src always succeeds. The destination write is
                // already the accumulator result (also for AX and AL).
                if mem || d.reg != acc {
                    let c = &mut self.c;
                    c.get(L_FA);
                    c.get(L_FB);
                    c.get(L_FR);
                    c.ops(&[EQZ, SELECT]);
                    self.wr_reg(acc)?;
                }
                if up {
                    self.spill(p.unwrap())?;
                }
                Ok(())
            }
            M::Call => {
                let o = ops[0];
                let nxt = i.end();
                if o.t == OT::Imm {
                    self.emit_call(cx, Some(o.imm as u32), nxt)
                } else {
                    self.rd(cx, &o, Some(32))?;
                    self.c.set(L_T1);
                    self.emit_call(cx, None, nxt)
                }
            }
            _ if matches!(i.cls, Cls::Jcc(_)) => Ok(()),
            M::Jmp | M::Ret | M::Loop | M::Jecxz | M::Int3 | M::Hlt | M::Ud2 | M::Retf | M::Int | M::Into => Ok(()),
            _ => bad(i.name()),
        }
    }

    fn shift(&mut self, cx: &Cx, i: &Ins, p: Option<usize>, up: bool) -> R<()> {
        let ops = &i.ops;
        let d = ops[0];
        let w = d.size as u32 * 8;
        let s = ops.get(1).copied();
        let imm = s.is_none() || s.unwrap().t == OT::Imm;
        let cnt: Option<i64> = if imm { Some(s.map(|s| s.imm).unwrap_or(1) & 31) } else { None };
        if imm && cnt == Some(0) {
            return Ok(());
        }
        if let Some(p) = p {
            self.ps[p].cnt = cnt.unwrap_or(0) as u32;
        }
        let mem = d.t == OT::Mem;
        let mut mem_off = self.c.g;
        if mem {
            let d_off = self.addr_fold(cx, &d.mem, true, cx.m.superopt)?;
            mem_off = self.c.g + d_off;
            self.c.tee(L_EA);
            self.c.get(L_EA);
            self.c.load(w, Some(mem_off), false);
        } else {
            self.rd(cx, &d, None)?;
        }
        if up {
            self.c.tee(L_FA);
        }
        if up && !imm {
            // Preserve the count even for shl ecx,cl.
            self.rd_reg(9)?;
            self.c.i32(31);
            self.c.op(AND);
            self.c.set(L_FC);
        }
        let k = shift_kind(i.mn).unwrap();
        let wi = w as i64;
        if matches!(k, PK::Rol | PK::Ror) && w < 32 {
            self.c.set(L_T2);
            if imm {
                self.c.i32(cnt.unwrap() % wi);
            } else {
                self.rd_reg(9)?;
                self.c.i32(31);
                self.c.op(AND);
                self.c.i32(wi);
                self.c.op(REM_U);
            }
            let c = &mut self.c;
            c.set(L_T0);
            if k == PK::Ror {
                c.i32(wi);
                c.get(L_T0);
                c.op(SUB);
                c.i32(wi);
                c.op(REM_U);
                c.set(L_T0);
            }
            c.get(L_T2);
            c.get(L_T0);
            c.op(SHL);
            c.get(L_T2);
            c.i32(wi);
            c.get(L_T0);
            c.op(SUB);
            c.ops(&[SHR_U, OR]);
            c.mask(w);
        } else {
            if k == PK::Sar {
                self.c.sx(w);
            }
            if imm {
                self.c.i32(cnt.unwrap());
            } else {
                self.rd_reg(9)?;
                self.c.i32(31);
                self.c.op(AND);
            }
            self.c.op(match k {
                PK::Shl => SHL,
                PK::Shr => SHR_U,
                PK::Sar => SHR_S,
                PK::Rol => ROTL,
                _ => ROTR,
            });
            self.c.mask(w);
        }
        if up {
            self.c.tee(L_FR);
        }
        if mem {
            self.c.store(w, Some(mem_off));
        } else {
            self.wr_reg(d.reg)?;
        }
        if up {
            if imm {
                self.spill(p.unwrap())?;
            } else {
                self.shift_flags(i.mn, p.unwrap(), L_FC)?;
            }
        }
        Ok(())
    }

    // A masked count of zero leaves every flag unchanged. OF is only
    // defined for one bit. In that case it is the change of sign bit.
    fn shift_flags(&mut self, m: M, p: usize, count: u32) -> R<()> {
        let w = self.ps[p].w as i64;
        self.c.get(count);
        self.c.ops(&[IF, 0x40]);
        for f in FLAGS6 {
            if self.ps[p].mat & f == 0 {
                continue;
            }
            let c = &mut self.c;
            match f {
                CF => {
                    match m {
                        M::Rol => c.get(L_FR),
                        M::Ror => {
                            c.get(L_FR);
                            c.i32(w - 1);
                            c.op(SHR_U);
                        }
                        M::Shl | M::Sal | M::Shld => {
                            c.get(L_FA);
                            c.i32(w);
                            c.get(count);
                            c.ops(&[SUB, SHR_U]);
                        }
                        _ => {
                            c.get(L_FA);
                            if m == M::Sar {
                                c.sx(w as u32);
                            }
                            c.get(count);
                            c.i32(1);
                            c.ops(&[SUB, SHR_U]);
                        }
                    }
                    c.i32(1);
                    c.op(AND);
                }
                OF => {
                    c.get(L_FA);
                    c.get(L_FR);
                    c.op(XOR);
                    c.i32(w - 1);
                    c.op(SHR_U);
                }
                _ => self.fexpr(p, f)?,
            }
            self.c.set(flag_local(f));
        }
        self.c.op(END);
        Ok(())
    }

    fn rc1(&mut self, cx: &Cx, i: &Ins, p: Option<usize>, up: bool) -> R<()> {
        let ops = &i.ops;
        let d = ops[0];
        let w = d.size as u32 * 8;
        let s = ops.get(1).copied();
        if let Some(s) = s {
            if s.t == OT::Imm && s.imm & 31 == 0 {
                return Ok(());
            }
            if !(s.t == OT::Imm && (s.imm & 31) == 1) {
                return bad(format!("{}:count", i.name()));
            }
        }
        let pc = self.cons.get(&i.address).copied().flatten();
        self.flag(pc, CF)?;
        self.c.set(L_FC);
        let mem = d.t == OT::Mem;
        let mut mem_off = self.c.g;
        if mem {
            let d_off = self.addr_fold(cx, &d.mem, true, cx.m.superopt)?;
            mem_off = self.c.g + d_off;
            self.c.tee(L_EA);
            self.c.get(L_EA);
            self.c.load(w, Some(mem_off), false);
        } else {
            self.rd(cx, &d, None)?;
        }
        let is_rcl = i.mn == M::Rcl;
        let c = &mut self.c;
        c.set(L_T0);
        if up {
            c.get(L_T0);
            if is_rcl {
                c.i32(w as i64 - 1);
                c.op(SHR_U);
            }
            c.i32(1);
            c.op(AND);
            c.set(L_FA);
        }
        c.get(L_T0);
        if is_rcl {
            c.i32(1);
            c.op(SHL);
            c.get(L_FC);
            c.op(OR);
            c.mask(w);
        } else {
            c.i32(1);
            c.op(SHR_U);
            c.get(L_FC);
            c.i32(w as i64 - 1);
            c.ops(&[SHL, OR]);
        }
        c.set(L_T1);
        if up {
            c.get(L_T1);
            c.i32(w as i64 - 1);
            c.op(SHR_U);
            if is_rcl {
                c.get(L_FA);
            } else {
                c.get(L_T1);
                c.i32(w as i64 - 2);
                c.op(SHR_U);
            }
            c.op(XOR);
            c.i32(1);
            c.op(AND);
            c.set(L_FB);
        }
        if mem {
            c.get(L_T1);
            c.store(w, Some(mem_off));
        } else {
            c.get(L_T1);
            self.wr_reg(d.reg)?;
        }
        if up {
            self.spill(p.unwrap())?;
        }
        Ok(())
    }

    fn mul(&mut self, cx: &Cx, i: &Ins, p: Option<usize>, up: bool) -> R<()> {
        let ops = &i.ops;
        if ops.len() == 1 {
            let s = ops[0];
            let w = s.size as u32 * 8;
            let sg = i.mn == M::Imul;
            if w == 32 {
                self.c.get(0);
                self.c.op(if sg { X64S } else { X64U });
                self.rd(cx, &s, None)?;
                let c = &mut self.c;
                c.op(if sg { X64S } else { X64U });
                c.op(I64_MUL);
                c.set(L_Q0);
                c.get(L_Q0);
                c.op(WRAP);
                c.set(0);
                c.get(L_Q0);
                c.i64(32);
                c.ops(&[I64_SHR_U, WRAP]);
                c.set(2);
                if up {
                    c.get(2);
                    if sg {
                        c.get(0);
                        c.i32(31);
                        c.op(SHR_S);
                        c.op(NE);
                    } else {
                        c.i32(0);
                        c.op(NE);
                    }
                    c.set(L_FA);
                    c.get(0);
                    c.set(L_FR);
                }
            } else {
                let acc = if w == 8 { 8u8 } else { 16 };
                self.rd_reg(acc)?;
                if sg {
                    self.c.sx(w);
                }
                self.rd(cx, &s, None)?;
                if sg {
                    self.c.sx(w);
                }
                self.c.op(MUL);
                self.c.set(L_T2);
                if w == 8 {
                    self.c.get(L_T2);
                    self.c.mask(16);
                    self.wr_reg(16)?;
                } else {
                    self.c.get(L_T2);
                    self.c.mask(16);
                    self.wr_reg(16)?;
                    self.c.get(L_T2);
                    self.c.i32(16);
                    self.c.op(SHR_U);
                    self.c.mask(16);
                    self.wr_reg(18)?;
                }
                if up {
                    let c = &mut self.c;
                    c.get(L_T2);
                    if sg {
                        c.get(L_T2);
                        c.sx(w);
                        c.op(NE);
                    } else {
                        c.i32(w as i64);
                        c.op(SHR_U);
                        c.i32(0);
                        c.op(NE);
                    }
                    c.set(L_FA);
                    c.get(L_T2);
                    c.mask(w);
                    c.set(L_FR);
                }
            }
            if up {
                self.spill(p.unwrap())?;
            }
            return Ok(());
        }
        let d = ops[0];
        let (s1, s2) = if ops.len() == 2 { (ops[0], ops[1]) } else { (ops[1], ops[2]) };
        let w = d.size as u32 * 8;
        if w != 32 {
            return bad("imul16");
        }
        if !up {
            self.rd(cx, &s1, None)?;
            self.rd(cx, &s2, Some(32))?;
            self.c.op(MUL);
            return self.wr_reg(d.reg);
        }
        self.rd(cx, &s1, None)?;
        self.c.op(X64S);
        self.rd(cx, &s2, Some(32))?;
        let c = &mut self.c;
        c.op(X64S);
        c.op(I64_MUL);
        c.set(L_Q0);
        c.get(L_Q0);
        c.op(WRAP);
        c.tee(L_FR);
        self.wr_reg(d.reg)?;
        let c = &mut self.c;
        c.get(L_Q0);
        c.get(L_FR);
        c.ops(&[X64S, I64_NE]);
        c.set(L_FA);
        self.spill(p.unwrap())
    }

    fn div(&mut self, cx: &Cx, i: &Ins) -> R<()> {
        let s = i.ops[0];
        let w = s.size as u32 * 8;
        let sg = i.mn == M::Idiv;
        if w == 32 {
            let c = &mut self.c;
            c.get(2);
            c.op(X64U);
            c.i64(32);
            c.op(I64_SHL);
            c.get(0);
            c.ops(&[X64U, I64_OR]);
            c.set(L_Q0);
            self.rd(cx, &s, None)?;
            let c = &mut self.c;
            c.op(if sg { X64S } else { X64U });
            c.set(L_Q1);
            c.get(L_Q0);
            c.get(L_Q1);
            c.op(if sg { I64_DIV_S } else { I64_DIV_U });
            c.tee(L_Q2);
            c.get(L_Q2);
            c.op(WRAP);
            c.op(if sg { X64S } else { X64U });
            c.op(I64_NE);
            c.hint(0);
            c.ops(&[IF, 0x40, UNREACHABLE, END]);
            c.get(L_Q0);
            c.get(L_Q1);
            c.ops(&[if sg { I64_REM_S } else { I64_REM_U }, WRAP]);
            c.set(2);
            c.get(L_Q2);
            c.op(WRAP);
            c.set(0);
            return Ok(());
        }
        if w == 8 {
            self.rd_reg(16)?;
            if sg {
                self.c.sx(16);
            }
        } else {
            self.rd_reg(18)?;
            self.c.i32(16);
            self.c.op(SHL);
            self.rd_reg(16)?;
            self.c.op(OR);
        }
        self.c.set(L_T0);
        self.rd(cx, &s, None)?;
        if sg {
            self.c.sx(w);
        }
        let c = &mut self.c;
        c.set(L_T1);
        c.get(L_T0);
        c.get(L_T1);
        c.op(if sg { DIV_S } else { DIV_U });
        c.tee(L_T2);
        if sg {
            c.get(L_T2);
            c.sx(w);
            c.op(NE);
        } else {
            c.i32(mask_of(w) as i64);
            c.op(GT_U);
        }
        c.hint(0);
        c.ops(&[IF, 0x40, UNREACHABLE, END]);
        c.get(L_T0);
        c.get(L_T1);
        c.op(if sg { REM_S } else { REM_U });
        c.mask(w);
        c.set(L_T0);
        if w == 8 {
            c.get(L_T2);
            c.mask(8);
            c.get(L_T0);
            c.i32(8);
            c.ops(&[SHL, OR]);
            self.wr_reg(16)
        } else {
            c.get(L_T2);
            c.mask(16);
            self.wr_reg(16)?;
            self.c.get(L_T0);
            self.wr_reg(18)
        }
    }

    /// Emit an atomic RMW (ADD/SUB/AND/OR/XOR/XCHG) on [ea_loc] with val_loc, leaving old value on stack.
    /// Uses native wasm i32.atomic.rmw.* on aligned addresses and a fenced plain fallback on misaligned 16/32-bit addresses.
    fn emit_atomic_rmw(&mut self, w: u32, rmw_op32: u8, plain_op: Option<u8>, ea_loc: u32, val_loc: u32) {
        if w == 8 {
            self.c.get(ea_loc);
            self.c.get(val_loc);
            self.c.atomic_mem(rmw_op32, 8);
            return;
        }
        let align_mask = if w == 32 { 3 } else { 1 };
        self.c.get(ea_loc);
        self.c.i32(align_mask);
        self.c.ops(&[AND, EQZ, IF, I32]);
        self.c.get(ea_loc);
        self.c.get(val_loc);
        self.c.atomic_mem(rmw_op32, w);
        self.c.op(ELSE);
        self.c.atomic_fence();
        self.c.get(ea_loc);
        self.c.ld(w);
        self.c.set(L_T0);
        self.c.get(ea_loc);
        if let Some(pop) = plain_op {
            self.c.get(L_T0);
            self.c.get(val_loc);
            self.c.op(pop);
            self.c.mask(w);
        } else {
            self.c.get(val_loc);
        }
        self.c.stg(w);
        self.c.atomic_fence();
        self.c.get(L_T0);
        self.c.op(END);
    }

    /// Emit an atomic cmpxchg on [ea_loc] expecting exp_loc and replacing with new_loc, leaving old value on stack.
    fn emit_atomic_cmpxchg(&mut self, w: u32, ea_loc: u32, exp_loc: u32, new_loc: u32) {
        if w == 8 {
            self.c.get(ea_loc);
            self.c.get(exp_loc);
            self.c.get(new_loc);
            self.c.atomic_mem(ATOMIC_RMW_CMPXCHG, 8);
            return;
        }
        let align_mask = if w == 32 { 3 } else { 1 };
        self.c.get(ea_loc);
        self.c.i32(align_mask);
        self.c.ops(&[AND, EQZ, IF, I32]);
        self.c.get(ea_loc);
        self.c.get(exp_loc);
        self.c.get(new_loc);
        self.c.atomic_mem(ATOMIC_RMW_CMPXCHG, w);
        self.c.op(ELSE);
        self.c.atomic_fence();
        self.c.get(ea_loc);
        self.c.ld(w);
        self.c.tee(L_T0);
        self.c.get(exp_loc);
        self.c.ops(&[EQ, IF, 0x40]);
        self.c.get(ea_loc);
        self.c.get(new_loc);
        self.c.stg(w);
        self.c.op(END);
        self.c.atomic_fence();
        self.c.get(L_T0);
        self.c.op(END);
    }

    fn bt(&mut self, cx: &Cx, i: &Ins, p: Option<usize>, up: bool) -> R<()> {
        let (d, s) = (i.ops[0], i.ops[1]);
        let w = d.size as u32 * 8;
        let m = i.mn;
        if d.t == OT::Mem && i.lock && m != M::Bt {
            if s.t == OT::Reg {
                self.addr(cx, &d.mem, true)?;
                self.rd(cx, &s, Some(32))?;
                self.c.i32(if w == 32 { 5 } else { 4 });
                self.c.op(SHR_S);
                self.c.i32((w / 8) as i64);
                self.c.ops(&[MUL, ADD]);
                self.c.set(L_EA);
                self.rd(cx, &s, Some(32))?;
                self.c.i32(w as i64 - 1);
                self.c.op(AND);
                self.c.set(L_T2);
            } else {
                self.addr(cx, &d.mem, true)?;
                self.c.set(L_EA);
                self.rd(cx, &s, Some(w))?;
                self.c.i32(w as i64 - 1);
                self.c.op(AND);
                self.c.set(L_T2);
            }
            self.c.i32(1);
            self.c.get(L_T2);
            self.c.op(SHL);
            let (rmw_op, plain_op) = if m == M::Bts {
                (ATOMIC_RMW_OR, OR)
            } else if m == M::Btr {
                self.c.i32(-1);
                self.c.op(XOR);
                (ATOMIC_RMW_AND, AND)
            } else {
                (ATOMIC_RMW_XOR, XOR)
            };
            self.c.set(L_T1);
            self.emit_atomic_rmw(w, rmw_op, Some(plain_op), L_EA, L_T1);
            self.c.get(L_T2);
            self.c.op(SHR_U);
            self.c.i32(1);
            self.c.op(AND);
            self.c.set(L_FR);
            if up {
                self.spill(p.unwrap())?;
            }
            return Ok(());
        }
        if d.t == OT::Mem && s.t == OT::Reg {
            self.addr(cx, &d.mem, true)?;
            self.rd(cx, &s, Some(32))?;
            self.c.i32(if w == 32 { 5 } else { 4 });
            self.c.op(SHR_S);
            self.c.i32((w / 8) as i64);
            self.c.ops(&[MUL, ADD]);
            self.c.set(L_EA);
            self.rd(cx, &s, Some(32))?;
            self.c.i32(w as i64 - 1);
            self.c.op(AND);
            self.c.set(L_T2);
            self.c.get(L_EA);
            self.c.ld(w);
        } else {
            if d.t == OT::Mem {
                self.addr(cx, &d.mem, true)?;
                self.c.set(L_EA);
                self.c.get(L_EA);
                self.c.ld(w);
            } else {
                self.rd(cx, &d, None)?;
            }
            self.rd(cx, &s, Some(w))?;
            self.c.i32(w as i64 - 1);
            self.c.op(AND);
            self.c.set(L_T2);
        }
        let c = &mut self.c;
        c.set(L_T0);
        c.get(L_T0);
        c.get(L_T2);
        c.op(SHR_U);
        c.i32(1);
        c.op(AND);
        c.set(L_FR);
        if m != M::Bt {
            c.get(L_T0);
            c.i32(1);
            c.get(L_T2);
            c.op(SHL);
            if m == M::Bts {
                c.op(OR);
            } else if m == M::Btr {
                c.i32(-1);
                c.ops(&[XOR, AND]);
            } else {
                c.op(XOR);
            }
            c.set(L_T0);
            if d.t == OT::Mem {
                c.get(L_EA);
                c.get(L_T0);
                c.stg(w);
            } else {
                c.get(L_T0);
                self.wr_reg(d.reg)?;
            }
        }
        if up {
            self.spill(p.unwrap())?;
        }
        Ok(())
    }

    fn delta(&mut self, n: i64) {
        let df = self.df_at.get(&self.cur).copied().unwrap_or(0);
        let c = &mut self.c;
        if df != -1 {
            c.i32(if df == 1 { -n } else { n });
        } else {
            c.i32(-n);
            c.i32(n);
            c.get(L_DF);
            c.op(SELECT);
        }
    }

    fn adv(&mut self, r: u32, n: i64) {
        self.c.get(r);
        self.delta(n);
        self.c.op(ADD);
        self.c.set(r);
    }

    fn string_once(&mut self, kind: &str, w: u32) -> R<()> {
        let n = (w / 8) as i64;
        let acc = match w {
            8 => 8u8,
            16 => 16,
            _ => 0,
        };
        match kind {
            "movs" => {
                self.c.get(7);
                self.c.get(6);
                self.c.ld(w);
                self.c.stg(w);
                self.adv(6, n);
                self.adv(7, n);
            }
            "stos" => {
                self.c.get(7);
                self.rd_reg(acc)?;
                self.c.stg(w);
                self.adv(7, n);
            }
            "lods" => {
                self.c.get(6);
                self.c.ld(w);
                self.wr_reg(acc)?;
                self.adv(6, n);
            }
            "cmps" => {
                let c = &mut self.c;
                c.get(6);
                c.ld(w);
                c.set(L_FA);
                c.get(7);
                c.ld(w);
                c.set(L_FB);
                c.get(L_FA);
                c.get(L_FB);
                c.op(SUB);
                c.mask(w);
                c.set(L_FR);
                self.adv(6, n);
                self.adv(7, n);
            }
            _ => {
                self.rd_reg(acc)?;
                let c = &mut self.c;
                c.set(L_FA);
                c.get(7);
                c.ld(w);
                c.set(L_FB);
                c.get(L_FA);
                c.get(L_FB);
                c.op(SUB);
                c.mask(w);
                c.set(L_FR);
                self.adv(7, n);
            }
        }
        Ok(())
    }

    fn string(&mut self, i: &Ins, kind: &str, w: u32, p: Option<usize>) -> R<()> {
        if i.rep == 0 {
            self.string_once(kind, w)?;
            if p.is_some() && self.used(p) {
                self.spill(p.unwrap())?;
            }
            return Ok(());
        }
        // Zero trips perform no address checks, pointer updates or flag writes.
        self.c.get(1);
        self.c.ops(&[IF, 0x40]);
        self.string_nonempty(i, kind, w, p)?;
        self.c.op(END);
        Ok(())
    }

    fn string_nonempty(&mut self, i: &Ins, kind: &str, w: u32, p: Option<usize>) -> R<()> {
        let n = (w / 8) as i64;
        let lg = 63 - (n as u64).leading_zeros() as i64; // n.bit_length() - 1
        let g = self.c.g as i64;
        let df = self.df_at.get(&i.address).copied().unwrap_or(0);
        if kind == "movs" && df == 1 {
            let gsize = gsize(self.c.g);
            let c = &mut self.c;
            c.get(1);
            c.i32(0x4000_0000 / n);
            c.op(GE_U);
            c.hint(0);
            c.ops(&[IF, 0x40, UNREACHABLE, END]);
            c.get(1);
            c.i32(lg);
            c.op(SHL);
            c.tee(L_T0);
            c.i32(n);
            c.op(SUB);
            c.set(L_T2);
            c.get(6);
            c.get(L_T2);
            c.op(SUB);
            c.i32(gsize);
            c.op(GE_U);
            c.get(7);
            c.get(L_T2);
            c.op(SUB);
            c.i32(gsize);
            c.ops(&[GE_U, OR]);
            c.hint(0);
            c.ops(&[IF, 0x40, UNREACHABLE, END]);
            c.get(6);
            c.get(7);
            c.op(SUB);
            c.get(L_T0);
            c.op(LT_U);
            c.get(6);
            c.get(7);
            c.ops(&[NE, AND]);
            c.hint(0);
            c.ops(&[IF, 0x40]);
            self.rep_loop(kind, w, i.rep)?;
            let c = &mut self.c;
            c.op(ELSE);
            c.get(7);
            c.get(L_T2);
            c.op(SUB);
            c.i32(g);
            c.op(ADD);
            c.get(6);
            c.get(L_T2);
            c.op(SUB);
            c.i32(g);
            c.op(ADD);
            c.get(L_T0);
            c.ops(&[0xfc, 0x0a, 0x00, 0x00]);
            c.get(6);
            c.get(L_T0);
            c.op(SUB);
            c.set(6);
            c.get(7);
            c.get(L_T0);
            c.op(SUB);
            c.set(7);
            c.i32(0);
            c.set(1);
            c.op(END);
            return Ok(());
        }
        if kind == "movs" && df == 0 {
            let gsize = gsize(self.c.g);
            let c = &mut self.c;
            c.get(1);
            c.i32(0x4000_0000 / n);
            c.op(GE_U);
            c.get(6);
            c.i32(gsize);
            c.ops(&[GE_U, OR]);
            c.get(7);
            c.i32(gsize);
            c.ops(&[GE_U, OR]);
            c.hint(0);
            c.ops(&[IF, 0x40, UNREACHABLE, END]);
            c.get(1);
            c.i32(lg);
            c.op(SHL);
            c.set(L_T0);
            c.get(7);
            c.get(6);
            c.op(SUB);
            c.get(L_T0);
            c.op(LT_U);
            c.get(7);
            c.get(6);
            c.ops(&[NE, AND]);
            c.hint(0);
            c.ops(&[IF, 0x40]);
            self.rep_loop(kind, w, i.rep)?;
            let c = &mut self.c;
            c.op(ELSE);
            c.get(7);
            c.i32(g);
            c.op(ADD);
            c.get(6);
            c.i32(g);
            c.op(ADD);
            c.get(L_T0);
            c.ops(&[0xfc, 0x0a, 0x00, 0x00]);
            c.get(6);
            c.get(L_T0);
            c.op(ADD);
            c.set(6);
            c.get(7);
            c.get(L_T0);
            c.op(ADD);
            c.set(7);
            c.i32(0);
            c.set(1);
            c.op(END);
            return Ok(());
        }
        if kind == "stos" && df == 0 {
            let gsize = gsize(self.c.g);
            let c = &mut self.c;
            c.get(1);
            c.i32(0x4000_0000 / n);
            c.op(GE_U);
            c.get(7);
            c.i32(gsize);
            c.ops(&[GE_U, OR]);
            c.hint(0);
            c.ops(&[IF, 0x40, UNREACHABLE, END]);
            c.get(1);
            c.i32(lg);
            c.op(SHL);
            c.set(L_T0);
            if w == 8 {
                c.i32(1);
            } else {
                self.rd_reg(if w == 16 { 16 } else { 0 })?;
                let c = &mut self.c;
                c.get(0);
                c.i32(0xff);
                c.op(AND);
                c.i32(0x0101_0101 & mask_of(w) as i64);
                c.ops(&[MUL, EQ]);
            }
            let c = &mut self.c;
            c.ops(&[IF, 0x40]);
            c.get(7);
            c.i32(g);
            c.op(ADD);
            c.get(0);
            c.get(L_T0);
            c.ops(&[0xfc, 0x0b, 0x00]);
            c.get(7);
            c.get(L_T0);
            c.op(ADD);
            c.set(7);
            c.i32(0);
            c.set(1);
            c.op(ELSE);
            self.rep_loop(kind, w, i.rep)?;
            self.c.op(END);
            return Ok(());
        }
        self.rep_loop(kind, w, i.rep)?;
        if p.is_some() && self.used(p) {
            self.spill(p.unwrap())?;
        }
        Ok(())
    }

    fn rep_loop(&mut self, kind: &str, w: u32, rep: u8) -> R<()> {
        let c = &mut self.c;
        c.ops(&[BLOCK, 0x40, LOOP, 0x40]);
        c.get(1);
        c.op(EQZ);
        c.br(1, true);
        self.string_once(kind, w)?;
        let c = &mut self.c;
        c.get(1);
        c.i32(1);
        c.op(SUB);
        c.set(1);
        if kind == "cmps" || kind == "scas" {
            c.get(L_FR);
            if rep == 2 {
                c.op(EQZ);
            } else {
                c.i32(0);
                c.op(NE);
            }
            c.br(1, true);
        }
        c.br(0, false);
        c.ops(&[END, END]);
        Ok(())
    }

    // -- x87 ---------------------------------------------------------------------------------------------------------
    pub fn x87_decode(&mut self) -> R<()> {
        self.x87s.clear();
        for &n in &self.rpo_list {
            for i in &self.nodes[n].insns {
                if let Some(xs) = x87_sem(i)? {
                    self.x87s.insert(i.address, xs);
                }
            }
        }
        Ok(())
    }

    fn opaque(&self, cx: &mut Cx, t: u32) -> bool {
        self.exits.contains(&t) || (self.foreign_targets.contains(&t) && cx.x87sig(t).is_none())
    }

    pub fn x87_flow(&mut self, cx: &mut Cx, full: bool) -> R<()> {
        let has_x87 = !self.x87s.is_empty();
        let mut has = has_x87;
        if !has {
            // b37f917 + 6384dfd: x87-free functions that directly call or tail-jump an ST-signature callee are not transparent
            'outer: for &n in &self.rpo_list {
                if let NK::Tail(Some(t)) = self.nodes[n].kind {
                    if !self.opaque(cx, t) && cx.x87sig(t).unwrap_or((0, 0)) != (0, 0) {
                        has = true;
                        break 'outer;
                    }
                }
                if let NT::Tail(t) = self.nodes[n].term {
                    if !self.opaque(cx, t) && cx.x87sig(t).unwrap_or((0, 0)) != (0, 0) {
                        has = true;
                        break 'outer;
                    }
                }
                for i in &self.nodes[n].insns {
                    if i.mn == M::Call && !i.far && !i.ops.is_empty() && i.ops[0].t == OT::Imm {
                        if cx.x87sig(i.ops[0].imm as u32).unwrap_or((0, 0)) != (0, 0) {
                            has = true;
                            break 'outer;
                        }
                    }
                }
            }
        }
        self.call_x87.clear();
        self.depth_at.clear();
        self.depth_after.clear();
        self.node_depth.clear();
        self.approx = self.x87s.values().any(|x| match x.op {
            XOp::Math1(_) | XOp::Fsincos | XOp::Fptan | XOp::Fpatan | XOp::Fyl2x => true,
            XOp::LdC(v) => v != 0.0 && v != 1.0,
            _ => false,
        });
        self.transparent = !has;
        if self.transparent {
            if full && self.rpo_list.iter().any(|&n| matches!(self.nodes[n].term, NT::Ijmp)) {
                return bad("x87-transparent-ijmp");
            }
            self.sig = (0, 0);
            return Ok(());
        }
        let _ = full;
        let (deficit, _) = self.x87_run(cx, 0, false, has_x87)?;
        let nin = deficit.max(0);
        if nin > 2 {
            return bad("x87-args>2");
        }
        let (_, outs) = self.x87_run(cx, nin, true, has_x87)?;
        let mut os: Vec<i32> = outs;
        os.sort_unstable();
        os.dedup();
        if os.len() > 1 || (!os.is_empty() && (*os.last().unwrap() > 1 || os[0] < 0)) {
            return bad("x87-return-depth");
        }
        self.sig = (nin, os.first().copied().unwrap_or(0));
        Ok(())
    }

    /// 1 if the x87 code (or a known ST-consuming direct call/tail, e.g. _CIsqrt, _ftol2_sse, _CIcos)
    /// after call insns[j] of node n (at depth d) reads one more ST value than it has on every forward path, else 0.
    /// Stops at unknown/non-ST calls or returns (preserving e49bba7 0x174a4d0), follows single-successor
    /// fall-throughs (b37f917), and traverses bounded acyclic 2-way branches/diamonds (e.g. MSVC u32->f64 fild/jge/fadd).
    fn unknown_ret_step(
        nodes: &[Node],
        x87s: &FxHashMap<u32, Xs>,
        mut n: usize,
        mut j: usize,
        d: i32,
        mut r: i32,
        splits: u8,
        seen: &mut FxHashSet<usize>,
        sig: &mut impl FnMut(u32, bool) -> Option<(i32, i32)>,
    ) -> i32 {
        let mut pushed = Vec::new();
        let res = 'walk: loop {
            if !seen.insert(n) {
                break 'walk 0;
            }
            pushed.push(n);
            let node = &nodes[n];
            if j == usize::MAX {
                if let NK::Tail(Some(t)) = node.kind {
                    if let Some((cn, _)) = sig(t, true) {
                        if cn > d + r {
                            break 'walk 1;
                        }
                    }
                    break 'walk 0;
                }
            }
            let start = if j == usize::MAX { 0 } else { j + 1 };
            for i in &node.insns[start..] {
                if let Some(xs) = x87s.get(&i.address) {
                    if xs.need > d + r {
                        break 'walk 1;
                    }
                    r += xs.delta;
                } else if i.mn == M::Call && !i.far {
                    if !i.ops.is_empty() && i.ops[0].t == OT::Imm {
                        if let Some((cn, co)) = sig(i.ops[0].imm as u32, false) {
                            if cn > d + r {
                                break 'walk 1;
                            }
                            if cn > 0 || co > 0 {
                                r += co - cn;
                                continue;
                            }
                        }
                    }
                    break 'walk 0;
                } else if i.mn == M::Ret && !i.far {
                    break 'walk 0;
                }
            }
            if let NT::Tail(t) = node.term {
                if let Some((cn, _)) = sig(t, true) {
                    if cn > d + r {
                        break 'walk 1;
                    }
                }
                break 'walk 0;
            }
            if node.succ.len() == 1 {
                n = node.succ[0];
                j = usize::MAX;
                continue;
            }
            if node.succ.len() == 2 && splits > 0 {
                let (s0, s1) = (node.succ[0], node.succ[1]);
                if Self::unknown_ret_step(nodes, x87s, s0, usize::MAX, d, r, splits - 1, seen, sig) == 1 {
                    break 'walk Self::unknown_ret_step(nodes, x87s, s1, usize::MAX, d, r, splits - 1, seen, sig);
                }
            }
            break 'walk 0;
        };
        for p in pushed {
            seen.remove(&p);
        }
        res
    }

    fn unknown_ret_in(
        nodes: &[Node],
        x87s: &FxHashMap<u32, Xs>,
        n: usize,
        j: usize,
        d: i32,
        mut sig: impl FnMut(u32, bool) -> Option<(i32, i32)>,
    ) -> i32 {
        let mut seen = FxHashSet::default();
        Self::unknown_ret_step(nodes, x87s, n, j, d, 0, 3, &mut seen, &mut sig)
    }

    /// True if every instruction after call `insns[j]` of node `n` along single-successor fall-throughs
    /// reaches a `ret` without executing any x87 op or another call (e.g. `call edx; pop ...; ret 0x10`).
    fn clean_tail_ret(nodes: &[Node], x87s: &FxHashMap<u32, Xs>, mut n: usize, mut j: usize) -> bool {
        let mut seen = FxHashSet::default();
        while seen.insert(n) {
            let node = &nodes[n];
            let start = if j == usize::MAX { 0 } else { j + 1 };
            for i in &node.insns[start..] {
                if x87s.contains_key(&i.address) {
                    return false;
                }
                if i.mn == M::Call && !i.far {
                    return false;
                }
                if i.mn == M::Ret && !i.far {
                    return true;
                }
            }
            if matches!(node.term, NT::Ret) {
                return true;
            }
            if node.succ.len() != 1 {
                return false;
            }
            n = node.succ[0];
            j = usize::MAX;
        }
        false
    }

    fn unknown_ret(&self, cx: &mut Cx, n: usize, j: usize, d: i32) -> i32 {
        let r = Self::unknown_ret_in(&self.nodes, &self.x87s, n, j, d, |t, is_tail| {
            if is_tail && self.opaque(cx, t) {
                None
            } else {
                cx.x87sig(t)
            }
        });
        if r != 0 {
            return r;
        }
        if d == 0 && Self::clean_tail_ret(&self.nodes, &self.x87s, n, j) && cx.caller_proves_st0(self.entry) {
            return 1;
        }
        0
    }

    fn x87_run(&mut self, cx: &mut Cx, e: i32, strict: bool, has: bool) -> R<(i32, Vec<i32>)> {
        let mut din: FxHashMap<usize, i32> = FxHashMap::default();
        din.insert(self.rpo_list[0], e);
        let mut deficit = 0i32;
        let mut outs = vec![];
        let rl = self.rpo_list.clone();
        for &n in &rl {
            let Some(&d0) = din.get(&n) else { continue };
            let mut d = d0;
            self.node_depth.insert(n, d);
            if let NK::Tail(t) = self.nodes[n].kind {
                let t = t.unwrap();
                if self.opaque(cx, t) {
                    continue;
                }
                let (cn, co) = self.callsig(cx, t);
                if strict && d != cn && has {
                    return bad("x87-tail-depth");
                }
                deficit = deficit.max(cn - d);
                outs.push(d - cn + co);
                continue;
            }
            let ninsn = self.nodes[n].insns.len();
            for j in 0..ninsn {
                let i = self.nodes[n].insns[j].clone();
                let a = i.address;
                let (need, delta);
                if let Some(xs) = self.x87s.get(&a) {
                    need = xs.need;
                    delta = xs.delta;
                } else if i.mn == M::Call && !i.far {
                    let o = i.ops[0];
                    let sig = if o.t == OT::Imm { cx.x87sig(o.imm as u32) } else { None };
                    let sig = sig.unwrap_or_else(|| (0, self.unknown_ret(cx, n, j, d)));
                    self.call_x87.insert(a, sig);
                    need = sig.0;
                    delta = sig.1 - sig.0;
                } else {
                    need = 0;
                    delta = 0;
                }
                deficit = deficit.max(need - d);
                if strict && (need > d || d + delta > 8) {
                    return bad("x87-stack-range");
                }
                self.depth_at.insert(a, d);
                d += delta;
                self.depth_after.insert(a, d);
            }
            match self.nodes[n].term.clone() {
                NT::Ret => outs.push(d),
                // An indirect tail jump hands its live ST values to a callee of unknown signature: no exit depth
                // can be derived, so the signature is unknown rather than silently missing this exit's pushes.
                NT::Ijmp if strict && has && d != 0 => return bad("x87-ijmp-depth"),
                NT::Tail(t) => {
                    if self.opaque(cx, t) {
                    } else {
                        let (cn, co) = self.callsig(cx, t);
                        if strict && has && d != cn {
                            return bad("x87-tail-depth");
                        }
                        deficit = deficit.max(cn - d);
                        outs.push(d - cn + co);
                    }
                }
                _ => {}
            }
            let succ = self.nodes[n].succ.clone();
            for sc in succ {
                if let Some(&v) = din.get(&sc) {
                    if v != d && strict {
                        return bad("x87-depth-merge");
                    }
                    if v == d {
                        // python: `if sc in din and din[sc] != d` else din[sc] = d
                        din.insert(sc, d);
                    }
                } else {
                    din.insert(sc, d);
                }
            }
        }
        Ok((deficit, outs))
    }

    fn mem_load(&mut self, cx: &Cx, i: &Ins, kind: MK) -> R<()> {
        let mo = *i.ops.iter().find(|o| o.t == OT::Mem).unwrap();
        if self.stk_active {
            match kind {
                MK::F32 if self.stk_try_rd_f32(&mo.mem) => {
                    self.c.op(F64_PROMOTE);
                    return Ok(());
                }
                MK::F64 if self.stk_try_rd_f64(&mo.mem) => {
                    return Ok(());
                }
                MK::I32 if self.stk_try_rd_i32(&mo.mem) => {
                    self.c.op(F64_CVT_I32S);
                    return Ok(());
                }
                _ => {}
            }
        }
        let d_off = self.addr_fold(cx, &mo.mem, true, cx.m.superopt)?;
        let off = self.c.g + d_off;
        match kind {
            MK::F80 => return bad("x87:fld80"),
            MK::F32 => {
                self.c.gmem_off(F32_LOAD, off);
                self.stk_record_load_miss(&mo.mem, StkKind::F32, 4, cx.m.fast_nan);
                self.c.op(F64_PROMOTE);
            }
            MK::F64 => {
                self.c.gmem_off(F64_LOAD, off);
                self.stk_record_load_miss(&mo.mem, StkKind::F64, 8, cx.m.fast_nan);
            }
            MK::I64 => {
                self.c.gmem_off(I64_LOAD, off);
                self.c.op(F64_CVT_I64S);
            }
            MK::I32 => {
                self.c.load(32, Some(off), false);
                self.stk_record_load_miss(&mo.mem, StkKind::I32, 4, cx.m.fast_nan);
                self.c.op(F64_CVT_I32S);
            }
            _ => {
                self.c.load(16, Some(off), kind == MK::I16);
                self.c.op(F64_CVT_I32S);
            }
        }
        Ok(())
    }

    fn x87_nan(&mut self, cx: &Cx) {
        if cx.m.fast_nan && !nan_trace() {
            return;
        }
        self.c.tee(L_FN);
        self.x87_fix_nan(cx);
        self.c.get(L_FN);
    }

    // Consume the raw result, leaving the corrected value in L_FN.
    fn x87_fix_nan(&mut self, cx: &Cx) {
        let va = self.cur;
        let c = &mut self.c;
        c.get(L_FN);
        c.op(F64_NE);
        if cx.m.superopt {
            c.hint(0);
        }
        c.ops(&[IF, 0x40]);
        if nan_trace() {
            c.i32(0);
            c.i32(va as i64);
            c.store(32, Some(0x1000));
        }
        c.get(L_FT0);
        c.op(0xbd);
        c.get(L_FT1);
        c.op(0xbd);
        c.call(cx.m.f_nan64, false);
        c.op(0xbf);
        c.set(L_FN);
        c.op(END);
    }

    fn round_fcw(&mut self, cx: &Cx) {
        let c = &mut self.c;
        c.set(L_FT1);
        c.get(L_FT1);
        c.op(F64_CEIL);
        c.get(L_FT1);
        c.op(F64_TRUNC);
        c.gget(cx.m.g_fcw);
        c.i32(10);
        c.op(SHR_U);
        c.i32(3);
        c.op(AND);
        c.tee(L_T2);
        c.i32(2);
        c.ops(&[EQ, SELECT]);
        c.get(L_FT1);
        c.op(F64_NEAREST);
        c.get(L_FT1);
        c.op(F64_FLOOR);
        c.get(L_T2);
        c.i32(0);
        c.ops(&[EQ, SELECT]);
        c.get(L_T2);
        c.i32(2);
        c.ops(&[GE_U, SELECT]);
    }

    // Replay must not reread guest memory. A later integer instruction may
    // change an address register, ESP or the original bytes themselves.
    fn src(&mut self, cx: &Cx, i: &Ins, s: Src, batch: Batch) -> R<()> {
        match s {
            Src::St(k) => {
                let l = self.st(k as i32, None)?;
                self.c.get(l);
            }
            Src::M(kind) => match batch {
                Batch::Single => self.mem_load(cx, i, kind)?,
                Batch::Capture(local) => {
                    self.mem_load(cx, i, kind)?;
                    self.c.tee(local);
                }
                Batch::Replay(local) | Batch::FinalNan(local) => self.c.get(local),
            },
            Src::Zero => self.c.f64(0.0),
        }
        Ok(())
    }

    // Sticky exceptions survive comparisons and calls, unlike the local C bits.
    // Ctx.fsw shares storage with host/rt.h, relative to the per-context XMM base.
    fn fsw_addr(c: &mut Code, cx: &Cx) {
        c.gget(cx.m.g_xb);
        c.i32(96 - 256);
        c.op(ADD);
    }

    fn x87_emit(&mut self, cx: &Cx, i: &Ins, xs: Xs, products: &Products) -> R<()> {
        self.x87_emit_inner(cx, i, xs, products, Batch::Single)
    }

    // Two adjacent arithmetic operations ending in a pop need no stack
    // backup: keep both raw results in temporaries until the guard passes.
    fn x87_pair(&mut self, cx: &Cx, first: &Ins, second: &Ins) -> R<bool> {
        let x = self.x87s[&first.address];
        let y = self.x87s[&second.address];
        let XOp::Arith { dst: 0, a, b, o } = x.op else { return Ok(false) };
        let XOp::Arith { dst, a: Src::St(lhs), b: Src::St(rhs), o: last } = y.op else { return Ok(false) };
        if x.delta != 0 || y.delta != -1 || dst == 0 || !((lhs == 0 && rhs == dst) || (lhs == dst && rhs == 0)) {
            return Ok(false);
        }
        let acc = self.st(dst as i32, None)?;
        self.src(cx, first, a, Batch::Single)?;
        self.c.tee(L_FT0);
        self.src(cx, first, b, Batch::Single)?;
        self.c.tee(L_FT1);
        self.c.op(o.opcode());
        self.c.set(L_FN);
        let operands = if lhs == 0 { [L_FN, acc] } else { [acc, L_FN] };
        let c = &mut self.c;
        c.get(operands[0]);
        c.get(operands[1]);
        c.op(last.opcode());
        c.tee(L_FZ);
        c.get(L_FZ);
        c.op(F64_NE);
        c.hint(0);
        c.ops(&[IF, 0x40]);
        // Only the intermediate result still needs a NaN test.
        c.get(L_FN);
        self.x87_fix_nan(cx);
        let c = &mut self.c;
        for local in operands {
            c.get(local);
            c.op(0xbd);
        }
        c.call(cx.m.f_nan64, false);
        c.op(0xbf);
        c.set(L_FZ);
        c.op(END);
        c.get(L_FZ);
        c.set(acc);
        self.cur = second.address;
        Ok(true)
    }

    /// Issue integer operations once, in order. Only x87 locals are
    /// rolled back if a surviving arithmetic result is NaN.
    fn x87_nan_batch(&mut self, cx: &mut Cx, insns: &[Rc<Ins>], products: &Products) -> R<usize> {
        // Do not replay loads or shuffles preceding the first arithmetic op.
        if !matches!(self.x87s[&insns[0].address].op, XOp::Arith { .. }) {
            return Ok(0);
        }
        let mut run_len = 0usize;
        let mut n_arith = 0usize;
        let mut next = X87_INPUT;
        for (idx, i) in insns.iter().take(64).enumerate() {
            let Some(&xs) = self.x87s.get(&i.address) else {
                if !i.lock && i.fc == iced_x86::FlowControl::Next && matches!(i.mn,
                    M::Mov | M::Movzx | M::Movsx | M::Lea | M::Add | M::Sub | M::Cmp | M::Test |
                    M::Xor | M::And | M::Or | M::Shl | M::Shr | M::Sar | M::Inc | M::Dec |
                    M::Push | M::Pop | M::Neg | M::Not | M::Nop) {
                    continue;
                }
                break;
            };
            if i.ops.iter().any(|o| o.t == OT::Mem) {
                if next as usize == X87_END {
                    break;
                }
                next += 1;
            }
            let Some(&d) = self.depth_at.get(&i.address) else { break };
            if d < xs.need || d + xs.delta > 8 || d > 8 {
                break;
            }
            if products.save.contains_key(&i.address) || products.divide.contains_key(&i.address) {
                break;
            }
            match xs.op {
                XOp::Nop | XOp::LdSt(_) | XOp::LdC(_) | XOp::StSt(_) | XOp::Fxch(_) | XOp::Un(UOp::Neg | UOp::Abs) => {}
                XOp::LdM(mk) if mk != MK::F80 => {}
                XOp::Arith { o: AOp::Add | AOp::Sub | AOp::Mul, .. } => {
                    n_arith += 1;
                    run_len = idx + 1;
                }
                _ => break,
            }
        }
        if n_arith < 2 {
            return Ok(0);
        }
        if run_len == 2 && self.x87_pair(cx, &insns[0], &insns[1])? {
            return Ok(2);
        }
        let d0 = self.depth_at[&insns[0].address];
        let mut written_mask = 0u8;
        let mut tainted = 0u8;
        let mut cur_d = d0;
        for i in &insns[..run_len] {
            let Some(&xs) = self.x87s.get(&i.address) else { continue };
            let d = self.depth_at[&i.address];
            match xs.op {
                XOp::LdM(_) | XOp::LdC(_) => {
                    let s = d as u8;
                    written_mask |= 1u8 << s;
                    tainted &= !(1u8 << s);
                }
                XOp::LdSt(k) => {
                    let src = (d - 1 - k as i32) as u8;
                    let dst = d as u8;
                    written_mask |= 1u8 << dst;
                    if (tainted >> src) & 1 != 0 {
                        tainted |= 1u8 << dst;
                    } else {
                        tainted &= !(1u8 << dst);
                    }
                }
                XOp::StSt(k) => {
                    let src = (d - 1) as u8;
                    let dst = (d - 1 - k as i32) as u8;
                    written_mask |= 1u8 << dst;
                    if (tainted >> src) & 1 != 0 {
                        tainted |= 1u8 << dst;
                    } else {
                        tainted &= !(1u8 << dst);
                    }
                }
                XOp::Fxch(k) => {
                    let a = (d - 1) as u8;
                    let b = (d - 1 - k as i32) as u8;
                    written_mask |= (1u8 << a) | (1u8 << b);
                    let ta = (tainted >> a) & 1;
                    let tb = (tainted >> b) & 1;
                    tainted = (tainted & !((1u8 << a) | (1u8 << b))) | (tb << a) | (ta << b);
                }
                XOp::Arith { dst, .. } => {
                    let t = (d - 1 - dst as i32) as u8;
                    written_mask |= 1u8 << t;
                    tainted |= 1u8 << t;
                }
                XOp::Un(UOp::Neg | UOp::Abs) => {
                    let t = (d - 1) as u8;
                    written_mask |= 1u8 << t;
                }
                _ => {}
            }
            cur_d = d + xs.delta;
        }
        let d_end = self.depth_after.get(&insns[run_len - 1].address).copied().unwrap_or(cur_d);
        let live_mask = if d_end <= 0 { 0u8 } else if d_end >= 8 { 0xffu8 } else { (1u8 << d_end) - 1 };
        let check_mask = tainted & live_mask;
        if check_mask == 0 {
            return Ok(0);
        }
        let init_mask = if d0 <= 0 { 0u8 } else if d0 >= 8 { 0xffu8 } else { (1u8 << d0) - 1 };
        let bak_mask = written_mask & init_mask;
        for s in 0..8u32 {
            if bak_mask & (1u8 << s) != 0 {
                self.c.get(L_S + s);
                self.c.set(X87_BAK + s);
            }
        }
        let mut input = X87_INPUT;
        for i in &insns[..run_len] {
            self.cur = i.address;
            self.depth = self.depth_at.get(&i.address).copied().unwrap_or(0);
            if let Some(&xs) = self.x87s.get(&i.address) {
                self.x87_emit_inner(cx, i, xs, products, Batch::Capture(input))?;
                input += i.ops.iter().any(|o| o.t == OT::Mem) as u32;
            } else {
                self.emit_insn(cx, i, products)?;
            }
        }
        let mut first = true;
        for s in 0..8u32 {
            if check_mask & (1u8 << s) != 0 {
                self.c.get(L_S + s);
                self.c.get(L_S + s);
                self.c.op(F64_NE);
                if !first {
                    self.c.op(OR);
                }
                first = false;
            }
        }
        self.c.hint(0);
        self.c.ops(&[IF, 0x40]);
        for s in 0..8u32 {
            if bak_mask & (1u8 << s) != 0 {
                self.c.get(X87_BAK + s);
                self.c.set(L_S + s);
            }
        }
        input = X87_INPUT;
        for (idx, i) in insns[..run_len].iter().enumerate() {
            let Some(&xs) = self.x87s.get(&i.address) else { continue };
            self.cur = i.address;
            self.depth = self.depth_at[&i.address];
            // A single live result already failed its guard. Resolve its
            // payload directly, without repeating the last op and test.
            let batch = match xs.op {
                XOp::Arith { dst, .. } if idx + 1 == run_len && check_mask == 1 << (self.depth - 1 - dst as i32) =>
                    Batch::FinalNan(input),
                _ => Batch::Replay(input),
            };
            self.x87_emit_inner(cx, i, xs, products, batch)?;
            input += i.ops.iter().any(|o| o.t == OT::Mem) as u32;
        }
        self.c.op(END);
        Ok(run_len)
    }

    fn x87_emit_inner(&mut self, cx: &Cx, i: &Ins, xs: Xs, products: &Products, batch: Batch) -> R<()> {
        let d = self.depth;
        match xs.op {
            XOp::Nop => {}
            XOp::Fnclex => {
                let c = &mut self.c;
                Self::fsw_addr(c, cx);
                Self::fsw_addr(c, cx);
                c.load(32, Some(0), false);
                c.i32(0x7f00);
                c.op(AND);
                c.store(32, Some(0));
            }
            XOp::LdM(k) => {
                self.src(cx, i, Src::M(k), batch)?;
                let l = self.st(0, Some(d + 1))?;
                self.c.set(l);
            }
            XOp::LdSt(k) => {
                let a = self.st(k as i32, None)?;
                let b = self.st(0, Some(d + 1))?;
                self.c.get(a);
                self.c.set(b);
            }
            XOp::LdC(v) => {
                self.c.f64(v);
                let l = self.st(0, Some(d + 1))?;
                self.c.set(l);
            }
            XOp::StM(a) => {
                if a == MK::F80 {
                    return bad("x87:fstp80");
                }
                let mo = *i.ops.iter().find(|o| o.t == OT::Mem).unwrap();
                let d_off = self.addr_fold(cx, &mo.mem, true, cx.m.superopt)?;
                let off = self.c.g + d_off;
                let s0 = self.st(0, None)?;
                self.c.get(s0);
                match a {
                    MK::F32 => {
                        self.c.op(F32_DEMOTE);
                        self.stk_record_store(&mo.mem, StkKind::F32, 4, cx.m.fast_nan);
                        self.c.gmem_off(F32_STORE, off);
                    }
                    MK::F64 => {
                        self.stk_record_store(&mo.mem, StkKind::F64, 8, cx.m.fast_nan);
                        self.c.gmem_off(F64_STORE, off);
                    }
                    _ => {
                        let (w, t) = match a {
                            MK::I16 => (16, false),
                            MK::I32 => (32, false),
                            MK::I64 => (64, false),
                            MK::I16T => (16, true),
                            MK::I32T => (32, true),
                            _ => (64, true),
                        };
                        if t {
                            self.c.op(F64_TRUNC);
                        } else {
                            self.round_fcw(cx);
                        }
                        let c = &mut self.c;
                        c.set(L_FT1);
                        let lim = (1u64 << (w - 1)) as f64;
                        if w == 64 {
                            c.get(L_FT1);
                            c.ops(&[0xfc, 0x06]);
                            c.i64(i64::MIN);
                        } else {
                            c.get(L_FT1);
                            c.ops(&[0xfc, 0x02]);
                            if w == 16 {
                                c.mask(16);
                            }
                            c.i32(1i64 << (w - 1));
                        }
                        c.get(L_FT1);
                        c.f64(-lim);
                        c.op(F64_GE);
                        c.get(L_FT1);
                        c.f64(lim);
                        c.ops(&[F64_LT, AND, SELECT]);
                        if w == 64 {
                            c.gmem_off(I64_STORE, off);
                        } else {
                            c.store(w, Some(off));
                        }
                    }
                }
            }
            XOp::StSt(k) => {
                let a = self.st(0, None)?;
                let b = self.st(k as i32, None)?;
                self.c.get(a);
                self.c.set(b);
            }
            XOp::Fxch(k) => {
                let a = self.st(0, None)?;
                let b = self.st(k as i32, None)?;
                let c = &mut self.c;
                c.get(a);
                c.set(L_FN);
                c.get(b);
                c.set(a);
                c.get(L_FN);
                c.set(b);
            }
            XOp::Arith { dst, a, b, o } => {
                let fast_nan = cx.m.fast_nan && !nan_trace();
                if !fast_nan && cx.m.superopt && !nan_trace() && a == b && matches!(o, AOp::Add | AOp::Mul)
                    && !matches!(batch, Batch::Capture(_)) && !products.save.contains_key(&i.address)
                {
                    // x+x and x*x are NaN only for a NaN input. Quiet that
                    // operand in place, preserving its sign and payload.
                    self.src(cx, i, a, batch)?;
                    let c = &mut self.c;
                    if !matches!(batch, Batch::FinalNan(_)) {
                        c.tee(L_FT0);
                        c.get(L_FT0);
                        c.op(o.opcode());
                        c.tee(L_FN);
                        c.get(L_FN);
                        c.op(F64_NE);
                        c.hint(0);
                        c.ops(&[IF, F64]);
                        c.get(L_FT0);
                    }
                    c.op(0xbd);
                    c.i64(1 << 51);
                    c.ops(&[I64_OR, 0xbf]);
                    if !matches!(batch, Batch::FinalNan(_)) {
                        c.op(ELSE);
                        c.get(L_FN);
                        c.op(END);
                    }
                    let l = self.st(dst as i32, None)?;
                    self.c.set(l);
                } else if matches!(batch, Batch::FinalNan(_)) {
                    self.src(cx, i, a, batch)?;
                    self.c.op(0xbd);
                    self.src(cx, i, b, batch)?;
                    self.c.op(0xbd);
                    self.c.call(cx.m.f_nan64, false);
                    self.c.op(0xbf);
                    let l = self.st(dst as i32, None)?;
                    self.c.set(l);
                } else if matches!(batch, Batch::Capture(_)) {
                    self.src(cx, i, a, batch)?;
                    self.src(cx, i, b, batch)?;
                    self.c.op(o.opcode());
                    let l = self.st(dst as i32, None)?;
                    self.c.set(l);
                } else {
                    let division = products.divide.get(&i.address);
                    let ze = if fast_nan && cx.m.obj && o == AOp::Div {
                        // Shipped 10-PE object build under --fast-nan: audited all 11,067 fnstsw ax sites
                        // across all 10 PEs (0 read ZE bit 2). Standalone emit keeps exact ZE for oracle tests.
                        Ze::Never
                    } else if cx.m.superopt && o == AOp::Div {
                        products.ze.get(&i.address).copied().unwrap_or(Ze::Both)
                    } else {
                        Ze::Both
                    };
                    let need_ft = !fast_nan
                        || products.save.contains_key(&i.address)
                        || division.is_some()
                        || (o == AOp::Div && ze != Ze::Never);
                    self.src(cx, i, a, batch)?;
                    if need_ft {
                        self.c.tee(L_FT0);
                    }
                    self.src(cx, i, b, batch)?;
                    if need_ft {
                        self.c.tee(L_FT1);
                    }
                    if let Some(&pair) = products.save.get(&i.address) {
                        self.c.get(L_FT0);
                        self.c.set(pair);
                        self.c.get(L_FT1);
                        self.c.set(pair + 1);
                    }
                    if let Some(&sources) = division {
                        self.c.ops(&[DROP, DROP]);
                        prepare_division(&mut self.c, sources, cx.m.superopt);
                    }
                    if o == AOp::Div && ze != Ze::Never {
                        // A finite, nonzero numerator over either signed zero raises ZE.
                        let c = &mut self.c;
                        c.get(L_FT1);
                        c.f64(0.0);
                        c.op(F64_EQ);
                        if cx.m.superopt {
                            c.hint(0);
                        }
                        c.ops(&[IF, 0x40]);
                        if ze == Ze::Both {
                            c.get(L_FT0);
                            c.op(F64_ABS);
                            c.f64(f64::INFINITY);
                            c.op(F64_LT);
                            c.get(L_FT0);
                            c.f64(0.0);
                            c.ops(&[F64_NE, AND, IF, 0x40]);
                        }
                        Self::fsw_addr(c, cx);
                        Self::fsw_addr(c, cx);
                        c.load(32, Some(0), false);
                        c.i32(4);
                        c.op(OR);
                        c.store(32, Some(0));
                        if ze == Ze::Both {
                            c.op(END);
                        }
                        c.op(END);
                    }
                    self.c.op(o.opcode());
                    self.x87_nan(cx);
                    if division.is_some() {
                        finish_division(&mut self.c, cx.m.superopt);
                    }
                    let l = self.st(dst as i32, None)?;
                    self.c.set(l);
                }
            }
            XOp::Un(u) => {
                let s0 = self.st(0, None)?;
                self.c.get(s0);
                match u {
                    UOp::Rnd => self.round_fcw(cx),
                    UOp::Sqrt => {
                        if !(cx.m.fast_nan && !nan_trace()) {
                            self.c.tee(L_FT0);
                            self.c.tee(L_FT1);
                        }
                        self.c.op(F64_SQRT);
                        self.x87_nan(cx);
                    }
                    UOp::Neg => self.c.op(F64_NEG),
                    UOp::Abs => self.c.op(F64_ABS),
                }
                self.c.set(s0);
            }
            XOp::Math1(k) => {
                let s0 = self.st(0, None)?;
                self.c.get(s0);
                self.c.call(cx.m.f_math[k], false);
                self.c.set(s0);
            }
            XOp::Fsincos => {
                let s0 = self.st(0, None)?;
                let sn = self.st(0, Some(d + 1))?;
                self.c.get(s0);
                self.c.call(cx.m.f_math[M_COS], false);
                self.c.set(sn);
                self.c.get(s0);
                self.c.call(cx.m.f_math[M_SIN], false);
                self.c.set(s0);
            }
            XOp::Fptan => {
                let s0 = self.st(0, None)?;
                self.c.get(s0);
                self.c.call(cx.m.f_math[M_TAN], false);
                self.c.set(s0);
                self.c.f64(1.0);
                let l = self.st(0, Some(d + 1))?;
                self.c.set(l);
            }
            XOp::Fpatan => {
                let (s1, s0) = (self.st(1, None)?, self.st(0, None)?);
                self.c.get(s1);
                self.c.get(s0);
                self.c.call(cx.m.f_math[M_ATAN2], false);
                self.c.set(s1);
            }
            XOp::Fyl2x => {
                let (s1, s0) = (self.st(1, None)?, self.st(0, None)?);
                self.c.get(s1);
                self.c.get(s0);
                self.c.call(cx.m.f_math[M_LOG2], false);
                self.c.op(F64_MUL);
                self.c.set(s1);
            }
            XOp::Cmp { src, flags } => {
                let s0 = self.st(0, None)?;
                self.c.get(s0);
                self.c.set(L_FT0);
                self.src(cx, i, src, batch)?;
                let c = &mut self.c;
                c.set(L_FT1);
                if !flags && self.skip_sw_va == i.address {
                    return Ok(());
                }
                c.get(L_FT0);
                c.get(L_FT0);
                c.op(F64_NE);
                c.get(L_FT1);
                c.get(L_FT1);
                c.ops(&[F64_NE, OR]);
                c.set(L_T2);
                if !flags {
                    c.i32(0x4500);
                    c.i32(0x100);
                    c.i32(0x4000);
                    c.i32(0);
                    c.get(L_FT0);
                    c.get(L_FT1);
                    c.ops(&[F64_EQ, SELECT]);
                    c.get(L_FT0);
                    c.get(L_FT1);
                    c.ops(&[F64_LT, SELECT]);
                    c.get(L_T2);
                    c.op(SELECT);
                    c.set(L_SW);
                } else {
                    let p = self.prod.get(&i.address).copied();
                    if self.used(p) {
                        let c = &mut self.c;
                        c.get(L_FT0);
                        c.get(L_FT1);
                        c.op(F64_LT);
                        c.get(L_T2);
                        c.op(OR);
                        c.set(L_FA);
                        c.get(L_FT0);
                        c.get(L_FT1);
                        c.op(F64_EQ);
                        c.get(L_T2);
                        c.op(OR);
                        c.set(L_FB);
                        c.get(L_T2);
                        c.set(L_FR);
                        self.spill(p.unwrap())?;
                    }
                }
            }
            XOp::Fxam => {
                let s0 = self.st(0, None)?;
                let c = &mut self.c;
                c.get(s0);
                c.set(L_FT0);
                c.i32(0x100);
                c.i32(0x500);
                c.i32(0x4000);
                c.i32(0x400);
                c.get(L_FT0);
                c.f64(0.0);
                c.ops(&[F64_EQ, SELECT]);
                c.get(L_FT0);
                c.op(F64_ABS);
                c.f64(f64::INFINITY);
                c.ops(&[F64_EQ, SELECT]);
                c.get(L_FT0);
                c.get(L_FT0);
                c.ops(&[F64_NE, SELECT]);
                c.get(L_FT0);
                c.op(0xbd);
                c.i64(63);
                c.ops(&[I64_SHR_U, WRAP]);
                c.i32(9);
                c.ops(&[SHL, OR]);
                c.set(L_SW);
            }
            XOp::FnstswAx | XOp::FnstswM => {
                self.emitted_top = true;
                let mem = matches!(xs.op, XOp::FnstswM);
                if mem {
                    let mo = *i.ops.iter().find(|o| o.t == OT::Mem).unwrap();
                    self.addr(cx, &mo.mem, true)?;
                }
                let c = &mut self.c;
                c.get(L_SW);
                Self::fsw_addr(c, cx);
                c.load(32, Some(0), false);
                c.i32(0xff);
                c.ops(&[AND, OR]);
                c.i32((((8 - d) & 7) << 11) as i64);
                c.op(OR);
                if mem {
                    c.stg(16);
                } else {
                    self.wr_reg(16)?;
                }
            }
            XOp::Fldcw => {
                let mo = *i.ops.iter().find(|o| o.t == OT::Mem).unwrap();
                self.addr(cx, &mo.mem, true)?;
                self.c.ld(16);
                self.c.gset(cx.m.g_fcw);
            }
            XOp::Fnstcw => {
                let mo = *i.ops.iter().find(|o| o.t == OT::Mem).unwrap();
                self.addr(cx, &mo.mem, true)?;
                self.c.gget(cx.m.g_fcw);
                self.c.stg(16);
            }
            XOp::Fcmov { k, cc } => {
                let (sk, s0) = (self.st(k as i32, None)?, self.st(0, None)?);
                self.c.get(sk);
                self.c.get(s0);
                let p = self.cons.get(&i.address).copied().flatten();
                self.cond(cc, p, false)?;
                self.c.op(SELECT);
                self.c.set(s0);
            }
        }
        Ok(())
    }

    // -- control flow ------------------------------------------------------------------------------------------------
    fn ctx_index(&self, e: CE) -> R<u32> {
        match self.ctx.iter().rposition(|&x| x == e) {
            Some(p) => Ok((self.ctx.len() - 1 - p) as u32),
            None => bad("emitter-error:ValueError:ctx"),
        }
    }

    fn emit_tree(&mut self, cx: &mut Cx, x: usize) -> R<()> {
        let mut ys: Vec<usize> = self.kids[x].iter().copied().filter(|&y| self.merge[y]).collect();
        ys.sort_by(|a, b| self.rpo[*b].cmp(&self.rpo[*a]));
        if self.loop_hdr[x] {
            self.c.ops(&[LOOP, 0x40]);
            self.ctx.push(CE::Loop(x));
            self.node_within(cx, x, &ys)?;
            self.ctx.pop();
            self.c.op(END);
            Ok(())
        } else {
            self.node_within(cx, x, &ys)
        }
    }

    fn node_within(&mut self, cx: &mut Cx, x: usize, ys: &[usize]) -> R<()> {
        if !ys.is_empty() {
            self.c.ops(&[BLOCK, 0x40]);
            self.ctx.push(CE::Block(ys[0]));
            self.node_within(cx, x, &ys[1..])?;
            self.ctx.pop();
            self.c.op(END);
            self.emit_tree(cx, ys[0])
        } else {
            self.emit_node(cx, x)
        }
    }

    fn branch(&mut self, cx: &mut Cx, x: usize, t: usize) -> R<()> {
        if self.dispatch {
            self.c.i32((self.pc_base + self.rpo[t]) as i64);
            self.c.set(L_PC);
            let d = self.ctx_index(CE::Dloop)?;
            self.c.br(d, false);
        } else if self.rpo[t] <= self.rpo[x] {
            let d = self.ctx_index(CE::Loop(t))?;
            self.c.br(d, false);
        } else if self.merge[t] {
            let d = self.ctx_index(CE::Block(t))?;
            self.c.br(d, false);
        } else {
            self.emit_tree(cx, t)?;
        }
        Ok(())
    }

    fn br_depth(&self, x: usize, t: usize) -> R<Option<u32>> {
        if self.dispatch {
            return Ok(None);
        }
        if self.rpo[t] <= self.rpo[x] {
            return Ok(Some(self.ctx_index(CE::Loop(t))?));
        }
        if self.merge[t] {
            return Ok(Some(self.ctx_index(CE::Block(t))?));
        }
        Ok(None)
    }

    fn emit_node(&mut self, cx: &mut Cx, x: usize) -> R<()> {
        self.xmm_dirty_marked = 0;
        self.stk_clear();
        self.stk_active = cx.m.superopt && !cx.m.observe && !self.in_snippet;
        self.stk_cur_esp = if self.stk_no_escape { self.stk_esp_in.get(x).copied().flatten() } else { None };
        match self.nodes[x].kind {
            NK::Tail(t) => {
                self.stk_active = false;
                self.depth = self.node_depth.get(&x).copied().unwrap_or(0);
                self.call_to(cx, t, true, None)?;
                return Ok(());
            }
            NK::Trap(_) => {
                self.stk_active = false;
                self.c.op(UNREACHABLE);
                return Ok(());
            }
            NK::Code => {}
        }
        let insns = self.nodes[x].insns.clone();
        let term = self.nodes[x].term.clone();
        let products = self.products(&insns);
        let fsw_fuse = self.fsw_jcc_fusion(cx, x, &insns, &term);
        if fsw_fuse.is_some_and(|f| !f.is_sahf && (f.imm & 0x38) != 0) {
            self.emitted_top = true;
        }
        self.skip_sw_va = fsw_fuse.filter(|f| f.skip_sw).map(|f| insns[f.cmp].address).unwrap_or(0);
        let fused_jcc = fsw_fuse.is_none() && self.can_fuse_stack_jcc(cx, &insns, &term);
        let emit_end = if fused_jcc {
            insns.len() - 2
        } else if fsw_fuse.is_some() {
            insns.len() - 1
        } else {
            insns.len()
        };
        self.stk_seg = 0;
        self.stk_shift_acc = 0;
        self.stk_hot = if self.stk_active {
            self.stk_prescan_hot(&insns, emit_end, self.stk_cur_esp)
        } else {
            FxHashSet::default()
        };
        if self.stk_hot.is_empty() {
            self.stk_active = false;
        }
        let mut idx = 0usize;
        while idx < emit_end {
            if fsw_fuse.is_some_and(|f| f.test == idx || (f.fsw == idx && !f.ax_live)) {
                idx += 1;
                continue;
            }
            let i = &insns[idx];
            self.cur = i.address;
            self.depth = self.depth_at.get(&i.address).copied().unwrap_or(0);
            if cx.m.superopt {
                if !(cx.m.fast_nan || nan_trace()) && self.x87s.contains_key(&i.address) {
                    let prev_act = self.stk_active;
                    self.stk_active = false;
                    let count = self.x87_nan_batch(cx, &insns[idx..emit_end], &products)?;
                    self.stk_active = prev_act;
                    if count > 0 {
                        self.stk_clear();
                        idx += count;
                        continue;
                    }
                }
                if !(cx.m.fast_nan && !nan_trace()) && matches!(i.mn, M::Addps | M::Subps | M::Mulps | M::Divps) {
                    let prev_act = self.stk_active;
                    self.stk_active = false;
                    let count = self.packed_run(cx, &insns[idx..emit_end])?;
                    self.stk_active = prev_act;
                    if count > 0 {
                        self.stk_clear();
                        idx += count;
                        continue;
                    }
                }
                // Collapse consecutive guest `pause` spin instructions into one atomic.fence (PhysXCore emits pause x6).
                if i.mn == M::Pause {
                    self.stk_clear();
                    self.c.atomic_fence();
                    idx += 1;
                    while idx < emit_end && insns[idx].mn == M::Pause {
                        idx += 1;
                    }
                    continue;
                }
                // Fuse adjacent `fstp/fst [mem]; fld [mem]` (same F32/F64 slot) -> store + register forward
                // Eliminates store-to-load forwarding stalls on MSVC /fp:precise round-to-f32 patterns (bit-exact memory & value).
                if idx + 1 < emit_end
                    && !fsw_fuse.is_some_and(|f| idx == f.cmp || idx + 1 == f.fsw || idx + 1 == f.test)
                {
                    let nj = &insns[idx + 1];
                    if let (Some(&xs0), Some(&xs1)) = (self.x87s.get(&i.address), self.x87s.get(&nj.address)) {
                        if let (XOp::StM(mk0), XOp::LdM(mk1)) = (xs0.op, xs1.op) {
                            if mk0 == mk1
                                && matches!(mk0, MK::F32 | MK::F64)
                                && (xs0.delta == -1 || (xs0.delta == 0 && self.depth < 8))
                                && xs1.delta == 1
                            {
                                if let (Some(mo0), Some(mo1)) = (
                                    i.ops.iter().find(|o| o.t == OT::Mem),
                                    nj.ops.iter().find(|o| o.t == OT::Mem),
                                ) {
                                    let (m0, m1) = (mo0.mem, mo1.mem);
                                    if m0.base == m1.base
                                        && m0.index == m1.index
                                        && m0.scale == m1.scale
                                        && m0.disp == m1.disp
                                        && m0.seg == m1.seg
                                    {
                                        let d_off = self.addr_fold(cx, &m0, true, cx.m.superopt)?;
                                        let off = self.c.g + d_off;
                                        let s0 = self.st(0, None)?;
                                        self.c.get(s0);
                                        if mk0 == MK::F32 {
                                            self.c.op(F32_DEMOTE);
                                            self.stk_record_store(&m0, StkKind::F32, 4, cx.m.fast_nan);
                                            self.c.tee(crate::sse::L_SR);
                                            self.c.gmem_off(F32_STORE, off);
                                            self.c.get(crate::sse::L_SR);
                                            self.c.op(F64_PROMOTE);
                                            let dst_l = if xs0.delta == -1 { s0 } else { self.st(0, Some(self.depth + 1))? };
                                            self.c.set(dst_l);
                                        } else {
                                            self.stk_record_store(&m0, StkKind::F64, 8, cx.m.fast_nan);
                                            self.c.gmem_off(F64_STORE, off);
                                            if xs0.delta == 0 {
                                                let dst_l = self.st(0, Some(self.depth + 1))?;
                                                self.c.get(s0);
                                                self.c.set(dst_l);
                                            }
                                        }
                                        self.stk_update_after_insn(i);
                                        idx += 2;
                                        continue;
                                    }
                                }
                            }
                        }
                    }
                }
                // Coalesce consecutive non-esp pushes into one ESP adjustment + offset-folded stores
                if i.mn == M::Push && !Self::op_uses_esp(&i.ops[0]) {
                    let mut run = 1usize;
                    while idx + run < emit_end && run < 16 {
                        let nj = &insns[idx + run];
                        if nj.mn == M::Push && !Self::op_uses_esp(&nj.ops[0]) {
                            run += 1;
                        } else {
                            break;
                        }
                    }
                    if run >= 2 {
                        let total = (4 * run) as i64;
                        self.c.get(4);
                        self.c.i32(total);
                        self.c.op(SUB);
                        self.c.set(4);
                        self.stk_shift(total);
                        self.stk_invalidate_range(0, total);
                        for j in 0..run {
                            let pj = &insns[idx + j];
                            self.cur = pj.address;
                            let disp = (4 * (run - 1 - j)) as u32;
                            self.c.get(4);
                            self.rd(cx, &pj.ops[0], Some(32))?;
                            self.stk_pending_load = None;
                            let off = self.c.g + disp;
                            self.c.store(32, Some(off));
                        }
                        idx += run;
                        continue;
                    }
                }
                // Fuse adjacent `movss xmmD, [mem]; shufps xmmD, xmmD, 0` -> `v128.load32_splat`
                if idx + 1 < emit_end && i.mn == M::Movss && i.ops.len() >= 2 && i.ops[0].t == OT::Reg && (24..32).contains(&i.ops[0].reg) && i.ops[1].t == OT::Mem {
                    let nj = &insns[idx + 1];
                    let dr = i.ops[0].reg;
                    if nj.mn == M::Shufps
                        && nj.ops.len() >= 3
                        && nj.ops[0].t == OT::Reg
                        && nj.ops[0].reg == dr
                        && nj.ops[1].t == OT::Reg
                        && nj.ops[1].reg == dr
                        && (nj.ops[2].imm & 255) == 0
                    {
                        self.emit_load32_splat(cx, (dr - 24) as u32, &i.ops[1].mem)?;
                        idx += 2;
                        continue;
                    }
                }
                // Fuse adjacent `cmp`/`test` + `setcc` / `cmovcc`
                if idx + 1 < emit_end && matches!(i.mn, M::Cmp | M::Test) {
                    let nj = &insns[idx + 1];
                    match nj.cls {
                        Cls::Setcc(cc) if self.can_fuse_cmp_test_cc(i, cc, nj.address) => {
                            let dst = nj.ops[0];
                            let ip = i.clone();
                            self.wr(cx, &dst, Some(8), &mut |me, cx| me.emit_cmp_test_cond(cx, &ip, cc, true))?;
                            self.stk_pending_load = None;
                            self.stk_update_after_insn(nj);
                            idx += 2;
                            continue;
                        }
                        Cls::Cmov(cc) if self.can_fuse_cmp_test_cc(i, cc, nj.address) => {
                            let (d, s) = (nj.ops[0], nj.ops[1]);
                            let w = d.size as u32 * 8;
                            let ip = i.clone();
                            self.wr(cx, &d, None, &mut |me, cx| {
                                me.rd(cx, &s, Some(w))?;
                                me.rd(cx, &d, Some(w))?;
                                me.emit_cmp_test_cond(cx, &ip, cc, false)?;
                                me.c.op(SELECT);
                                Ok(())
                            })?;
                            self.stk_pending_load = None;
                            self.stk_update_after_insn(nj);
                            idx += 2;
                            continue;
                        }
                        _ => {}
                    }
                }
            }
            self.emit_insn(cx, i, &products)?;
            self.stk_update_after_insn(i);
            idx += 1;
        }
        self.skip_sw_va = 0;
        let last = insns.last().unwrap().clone();
        self.cur = last.address;
        self.depth = self.depth_after.get(&last.address).copied().unwrap_or(self.depth);
        self.depth_end = self.depth;
        if !fused_jcc {
            self.stk_active = false;
            self.stk_clear();
        }
        match term {
            NT::Goto | NT::GotoCond => {
                if matches!(term, NT::GotoCond) && last.mn == M::Loop {
                    self.adv_loop();
                }
                let s = self.nodes[x].succ[0];
                self.branch(cx, x, s)?;
            }
            NT::Cond => {
                let (t, f) = (self.nodes[x].succ[0], self.nodes[x].succ[1]);
                let dt = self.br_depth(x, t)?;
                let df = self.br_depth(x, f)?;
                let invert_cc = cx.m.superopt && dt.is_none() && df.is_some() && matches!(last.cls, Cls::Jcc(_));
                if last.mn == M::Loop {
                    self.adv_loop();
                    self.c.get(1);
                } else if last.mn == M::Jecxz {
                    self.c.get(1);
                    self.c.op(EQZ);
                } else if let Some(f) = fsw_fuse {
                    let Cls::Jcc(cc) = last.cls else { return bad("jcc") };
                    self.emit_fsw_test_jcc(f, if invert_cc { cc ^ 1 } else { cc });
                } else if fused_jcc {
                    let Cls::Jcc(cc) = last.cls else { return bad("jcc") };
                    let eff_cc = if invert_cc { cc ^ 1 } else { cc };
                    let ip = &insns[insns.len() - 2];
                    self.cur = ip.address;
                    self.depth = self.depth_at.get(&ip.address).copied().unwrap_or(0);
                    self.emit_stack_jcc_cond(cx, ip, eff_cc)?;
                    self.stk_active = false;
                    self.stk_clear();
                    self.cur = last.address;
                    self.depth = self.depth_end;
                } else if invert_cc {
                    let Cls::Jcc(cc) = last.cls else { return bad("jcc") };
                    let p = self.cons.get(&last.address).copied().flatten();
                    self.cond(cc ^ 1, p, false)?;
                } else {
                    self.cond_of(&last, false)?;
                }
                if let Some(dt) = dt {
                    if cx.m.superopt && self.rpo[t] <= self.rpo[x] {
                        self.c.hint(1);
                    }
                    self.c.br(dt, true);
                    self.branch(cx, x, f)?;
                } else if let Some(df) = df {
                    if !invert_cc {
                        self.c.op(EQZ);
                    }
                    if cx.m.superopt && self.rpo[f] <= self.rpo[x] {
                        self.c.hint(1);
                    }
                    self.c.br(df, true);
                    self.branch(cx, x, t)?;
                } else {
                    self.c.ops(&[IF, 0x40]);
                    self.ctx.push(CE::If);
                    self.branch(cx, x, t)?;
                    self.c.op(ELSE);
                    self.branch(cx, x, f)?;
                    self.ctx.pop();
                    self.c.op(END);
                }
            }
            NT::Tail(t) => {
                self.call_to(cx, Some(t), true, None)?;
            }
            NT::Ret => {
                let imm = last.ops.first().map(|o| o.imm).unwrap_or(0);
                let rkey = (imm, self.depth);
                if self.shared_ret == Some(rkey) && self.ctx.contains(&CE::Ret(imm, self.depth)) {
                    if self.has_sse && !self.in_snippet && self.shared_ret_xmm.is_none() {
                        let fm = self.xmm_dirty_at_ret.get(&last.address).copied().unwrap_or(0);
                        self.xmm_flush_mask(cx, fm);
                    }
                    let d = self.ctx_index(CE::Ret(imm, self.depth))?;
                    self.c.br(d, false);
                } else {
                    self.ret_seq(cx, imm, None)?;
                }
            }
            NT::Ijmp => {
                self.rd(cx, &last.ops[0], Some(32))?;
                self.c.set(L_T1);
                self.call_to(cx, None, true, None)?;
            }
            NT::Switch(slots) => self.switch(cx, x, &last, &slots)?,
            NT::DSwitch(cands) => self.dswitch(cx, x, &last, &cands)?,
            NT::Trap | NT::Unset => self.c.op(UNREACHABLE),
        }
        Ok(())
    }

    fn adv_loop(&mut self) {
        let c = &mut self.c;
        c.get(1);
        c.i32(1);
        c.op(SUB);
        c.set(1);
    }

    fn nid_of(&self, t: u32) -> usize {
        *self.by_addr.get(&Key::A(t)).or_else(|| self.by_addr.get(&Key::Tail(Some(t)))).or_else(|| self.by_addr.get(&Key::Trap(Some(t)))).unwrap()
    }

    fn switch(&mut self, cx: &mut Cx, x: usize, i: &Ins, slots: &[(i64, u32)]) -> R<()> {
        let mem = i.ops[0].mem;
        let kmin = slots.first().unwrap().0;
        let kmax = slots.last().unwrap().0;
        let mut targets: Vec<usize> = vec![];
        for &(_, v) in slots {
            let n = self.nid_of(v);
            if !targets.contains(&n) {
                targets.push(n);
            }
        }
        let nt = targets.len();
        for _ in 0..nt + 1 {
            self.c.ops(&[BLOCK, 0x40]);
        }
        self.rd_reg(mem.index)?;
        if kmin != 0 {
            self.c.i32(kmin);
            self.c.op(SUB);
        }
        let mut tbl = vec![];
        let mut si = 0;
        for k in kmin..=kmax {
            if si < slots.len() && slots[si].0 == k {
                let n = self.nid_of(slots[si].1);
                tbl.push(targets.iter().position(|&t| t == n).unwrap());
                si += 1;
            } else {
                tbl.push(nt);
            }
        }
        self.c.op(BR_TABLE);
        self.c.uleb(tbl.len() as u64);
        for d in tbl {
            self.c.uleb(d as u64);
        }
        self.c.uleb(nt as u64);
        self.cases(cx, x, &targets)?;
        self.c.op(UNREACHABLE);
        Ok(())
    }

    fn cases(&mut self, cx: &mut Cx, x: usize, targets: &[usize]) -> R<()> {
        let nt = targets.len();
        for (j, &t) in targets.iter().enumerate() {
            self.c.op(END);
            let n = nt - j;
            for _ in 0..n {
                self.ctx.push(CE::Sw);
            }
            self.branch(cx, x, t)?;
            for _ in 0..n {
                self.ctx.pop();
            }
        }
        self.c.op(END);
        Ok(())
    }

    fn dswitch(&mut self, cx: &mut Cx, x: usize, i: &Ins, cands: &[u32]) -> R<()> {
        let mut targets: Vec<usize> = vec![];
        for &t in cands {
            let n = self.nid_of(t);
            if !targets.contains(&n) {
                targets.push(n);
            }
        }
        let nt = targets.len();
        self.rd(cx, &i.ops[0], Some(32))?;
        self.c.set(L_T1);
        for _ in 0..nt + 1 {
            self.c.ops(&[BLOCK, 0x40]);
        }
        self.c.i32(nt as i64);
        self.c.set(L_T2);
        for &t in cands {
            let pos = targets.iter().position(|&q| q == self.nid_of(t)).unwrap();
            let c = &mut self.c;
            c.i32(pos as i64);
            c.get(L_T2);
            c.get(L_T1);
            c.i32(t as i64);
            c.ops(&[EQ, SELECT]);
            c.set(L_T2);
        }
        self.c.get(L_T2);
        self.c.op(BR_TABLE);
        self.c.uleb(nt as u64);
        for d in 0..nt {
            self.c.uleb(d as u64);
        }
        self.c.uleb(nt as u64);
        self.cases(cx, x, &targets)?;
        self.depth = self.depth_end;
        self.call_to(cx, None, true, None)?;
        Ok(())
    }

    // -- P1-TURBO GPR liveness & symbolic callee-saved proof ---------------------------------------------------------
    fn insn_gpr_rw(&self, i: &Ins) -> (u8, u8, u8, bool) {
        let m = i.mn;
        let ops = &i.ops;
        if m == M::Mov && ops.len() == 2 && ops[0].t == OT::Reg && ops[1].t == OT::Reg && ops[0].reg == ops[1].reg {
            return (0, 0, 0, false);
        }
        if matches!(m, M::Or | M::And) && ops.len() == 2 && ops[0].t == OT::Reg && ops[1].t == OT::Reg && ops[0].reg == ops[1].reg {
            let r = if ops[0].reg <= 23 { 1u8 << reg32_of(ops[0].reg) } else { 0 };
            return (r, 0, 0, false);
        }
        if matches!(m, M::Xor | M::Sub) && ops.len() == 2 && ops[0].t == OT::Reg && ops[1].t == OT::Reg && ops[0].reg == ops[1].reg {
            let r = ops[0].reg;
            if r <= 7 {
                let bit = 1u8 << r;
                return (0, bit, bit, false);
            } else if r <= 23 {
                let bit = 1u8 << reg32_of(r);
                return (bit, 0, bit, false);
            }
            return (0, 0, 0, false);
        }
        let reads = i.gpr_r;
        let writes = i.gpr_w;
        let mut kills = 0u8;
        if matches!(m, M::Mov | M::Movzx | M::Movsx | M::Lea | M::Pop) && !ops.is_empty() && ops[0].t == OT::Reg && ops[0].reg <= 7 {
            kills |= 1u8 << ops[0].reg;
        }
        if m == M::Cdq {
            kills |= 1u8 << 2;
        }
        if m == M::Leave {
            kills |= (1u8 << 4) | (1u8 << 5);
        }
        let is_store = if let Some(xs) = self.x87s.get(&i.address) {
            matches!(xs.op, XOp::StM(_) | XOp::FnstswM | XOp::Fnstcw)
        } else if matches!(m, M::Push | M::Call) {
            true
        } else if matches!(string_kind(i), Some("movs") | Some("stos")) {
            true
        } else if !ops.is_empty() && ops[0].t == OT::Mem && !matches!(m, M::Cmp | M::Test | M::Bt | M::Lea | M::Jmp | M::Call) {
            true
        } else if m == M::Xchg && ops.iter().any(|o| o.t == OT::Mem) {
            true
        } else {
            false
        };
        (reads, kills, writes, is_store)
    }

    pub fn analyze_gpr_abi(&mut self, cx: &Cx) {
        const CS_MASK: u8 = (1 << 3) | (1 << 5) | (1 << 6) | (1 << 7);
        self.gpr_writes = 0;
        self.has_store = false;
        self.has_call_or_tail = false;
        self.has_non_direct_call = false;
        self.direct_callees.clear();
        self.direct_tail_targets.clear();
        self.direct_call_sites.clear();
        self.live_after_call.clear();
        let nn = self.nodes.len();
        let mut b_use = vec![0u8; nn];
        let mut b_kill = vec![0u8; nn];
        let mut insn_rw: FxHashMap<u32, (u8, u8, u8)> = FxHashMap::default();
        let im = cx.lf.im;
        for &n in &self.rpo_list {
            let nd = &self.nodes[n];
            match nd.kind {
                NK::Tail(t) => {
                    self.has_call_or_tail = true;
                    if let Some(a) = t {
                        self.direct_tail_targets.push(a);
                    }
                    b_use[n] = 0xff;
                    continue;
                }
                NK::Trap(_) => continue,
                NK::Code => {}
            }
            match nd.term {
                NT::Tail(t) => {
                    self.has_call_or_tail = true;
                    self.direct_tail_targets.push(t);
                }
                NT::Ijmp | NT::DSwitch(_) => {
                    self.has_call_or_tail = true;
                    self.has_non_direct_call = true;
                }
                _ => {}
            }
            let mut u = 0u8;
            let mut k = 0u8;
            let insns = &nd.insns;
            for (idx_i, i) in insns.iter().enumerate() {
                let (rs, ks, ws, st) = if i.mn == M::Call && !i.far {
                    self.has_call_or_tail = true;
                    self.has_store = true;
                    let o = i.ops[0];
                    let nxt_i = insns.get(idx_i + 1);
                    let is_cdecl_site = nxt_i
                        .map(|ni| ni.mn == M::Add && ni.ops.len() == 2 && ni.ops[0].t == OT::Reg && ni.ops[0].reg == 4 && ni.ops[1].t == OT::Imm && ni.ops[1].imm > 0)
                        .unwrap_or(false);
                    let is_iat_site = o.t == OT::Mem && o.mem.base == RNONE && o.mem.index == RNONE && im.iat.contains(&(o.mem.disp as u32));
                    let call_rs = if is_cdecl_site || is_iat_site { (1 << 3) | (1 << 4) | (1 << 5) | (1 << 6) | (1 << 7) } else { 0xffu8 };
                    if o.t == OT::Imm {
                        let t = o.imm as u32;
                        self.direct_callees.push(t);
                        self.direct_call_sites.push((t, i.address));
                        (call_rs, 0u8, (1 << 0) | (1 << 1) | (1 << 2) | (1 << 4), true)
                    } else {
                        self.has_non_direct_call = true;
                        (call_rs, 0u8, 0xffu8, true)
                    }
                } else {
                    self.insn_gpr_rw(i)
                };
                insn_rw.insert(i.address, (rs, ks, ws));
                u |= rs & !k;
                k |= ks;
                self.gpr_writes |= ws;
                if st {
                    self.has_store = true;
                }
            }
            if matches!(nd.term, NT::Ret | NT::Tail(_) | NT::Ijmp | NT::DSwitch(_)) {
                u |= !k;
            }
            b_use[n] = u;
            b_kill[n] = k;
        }
        let mut live_in = vec![0u8; nn];
        let mut changed = true;
        while changed {
            changed = false;
            for &n in self.rpo_list.iter().rev() {
                let mut out = 0u8;
                for &s in &self.nodes[n].succ {
                    out |= live_in[s];
                }
                let v = b_use[n] | (out & !b_kill[n]);
                if v != live_in[n] {
                    live_in[n] = v;
                    changed = true;
                }
            }
        }
        // GPRs read before written (excluding artificial ret live-out)
        let mut r_use = vec![0u8; nn];
        let mut r_kill = vec![0u8; nn];
        for &n in &self.rpo_list {
            let nd = &self.nodes[n];
            if nd.kind != NK::Code {
                r_use[n] = if matches!(nd.kind, NK::Tail(_)) { 0xff } else { 0 };
                continue;
            }
            let (mut u, mut k) = (0u8, 0u8);
            for i in &nd.insns {
                let (rs, ks, _) = insn_rw[&i.address];
                u |= rs & !k;
                k |= ks;
            }
            if matches!(nd.term, NT::Tail(_) | NT::Ijmp | NT::DSwitch(_)) {
                u |= !k;
            }
            r_use[n] = u;
            r_kill[n] = k;
        }
        let mut rlive = vec![0u8; nn];
        changed = true;
        while changed {
            changed = false;
            for &n in self.rpo_list.iter().rev() {
                let mut out = 0u8;
                for &s in &self.nodes[n].succ {
                    out |= rlive[s];
                }
                let v = r_use[n] | (out & !r_kill[n]);
                if v != rlive[n] {
                    rlive[n] = v;
                    changed = true;
                }
            }
        }
        self.gpr_reads_in = rlive[self.rpo_list[0]];
        for &n in &self.rpo_list {
            let nd = &self.nodes[n];
            if nd.kind != NK::Code {
                continue;
            }
            let mut live = 0u8;
            for &s in &nd.succ {
                live |= live_in[s];
            }
            if matches!(nd.term, NT::Ret | NT::Tail(_) | NT::Ijmp | NT::DSwitch(_)) {
                live = 0xff;
            }
            for i in nd.insns.iter().rev() {
                if i.mn == M::Call && !i.far {
                    self.live_after_call.insert(i.address, live);
                }
                let (rs, ks, _) = insn_rw[&i.address];
                live = rs | (live & !ks);
            }
        }
        self.zero_cs_local = ((self.gpr_reads_in | self.gpr_writes) & CS_MASK) == 0;
        // Forward CFG symbolic stack-slot proof for callee-saved {ebx(0), ebp(1), esi(2), edi(3)} and ret_esp_ok
        #[derive(Clone, PartialEq, Eq)]
        struct SymSt {
            rv: [i8; 4], // index 0..3 -> reg 3,5,6,7; value = reg id or -1
            esp_o: Option<i32>,
            ebp_o: Option<i32>,
            sl: Vec<(i32, i8)>, // sorted by off
        }
        fn cs_idx(r: u8) -> Option<usize> {
            match r {
                3 => Some(0),
                5 => Some(1),
                6 => Some(2),
                7 => Some(3),
                _ => None,
            }
        }
        fn sl_get(sl: &[(i32, i8)], off: i32) -> i8 {
            sl.binary_search_by_key(&off, |x| x.0).map(|i| sl[i].1).unwrap_or(-1)
        }
        fn sl_set(sl: &mut Vec<(i32, i8)>, off: i32, val: i8) {
            match sl.binary_search_by_key(&off, |x| x.0) {
                Ok(i) => sl[i].1 = val,
                Err(i) => sl.insert(i, (off, val)),
            }
        }
        fn sl_del(sl: &mut Vec<(i32, i8)>, off: i32) {
            if let Ok(i) = sl.binary_search_by_key(&off, |x| x.0) {
                sl.remove(i);
            }
        }
        let mut st_in: Vec<Option<SymSt>> = vec![None; nn];
        st_in[self.rpo_list[0]] = Some(SymSt { rv: [3, 5, 6, 7], esp_o: Some(0), ebp_o: None, sl: vec![] });
        let mut cs_init_used = false;
        let mut ret_states: Vec<([i8; 4], Option<i32>)> = vec![];
        changed = true;
        let mut iters = 0;
        while changed && iters < 64 {
            changed = false;
            iters += 1;
            ret_states.clear();
            for &n in &self.rpo_list {
                let Some(mut st) = st_in[n].clone() else { continue };
                let nd = &self.nodes[n];
                if nd.kind != NK::Code {
                    continue;
                }
                for i in &nd.insns {
                    let m = i.mn;
                    let ops = &i.ops;
                    let (rs, _, ws) = insn_rw[&i.address];
                    if m == M::Ret {
                        continue;
                    }
                    if m == M::Mov && ops.len() == 2 && ops[0].t == OT::Reg && ops[1].t == OT::Reg && ops[0].reg == ops[1].reg {
                        continue;
                    }
                    if m == M::Push {
                        if let Some(eo) = st.esp_o.as_mut() {
                            *eo -= 4;
                        }
                        if ops[0].t == OT::Reg && ops[0].reg <= 7 {
                            let ri = ops[0].reg;
                            if let Some(ci) = cs_idx(ri) {
                                if st.rv[ci] == ri as i8 {
                                    if let Some(eo) = st.esp_o {
                                        sl_set(&mut st.sl, eo, ri as i8);
                                        continue;
                                    }
                                }
                            }
                            if let Some(eo) = st.esp_o {
                                sl_del(&mut st.sl, eo);
                            }
                        } else if let Some(eo) = st.esp_o {
                            sl_del(&mut st.sl, eo);
                        }
                        for (ci, r) in [3u8, 5, 6, 7].iter().enumerate() {
                            if (rs & (1 << r)) != 0 && st.rv[ci] == *r as i8 {
                                cs_init_used = true;
                            }
                        }
                        continue;
                    }
                    if m == M::Pop {
                        if ops[0].t == OT::Reg && ops[0].reg <= 7 {
                            let ri = ops[0].reg;
                            if let Some(ci) = cs_idx(ri) {
                                st.rv[ci] = st.esp_o.map(|eo| sl_get(&st.sl, eo)).unwrap_or(-1);
                                if ri == 5 {
                                    st.ebp_o = None;
                                }
                            }
                            if let Some(eo) = st.esp_o.as_mut() {
                                *eo += 4;
                            }
                            continue;
                        }
                        if let Some(eo) = st.esp_o.as_mut() {
                            *eo += 4;
                        }
                        st.sl.clear();
                        continue;
                    }
                    if m == M::Mov && ops.len() == 2 && ops[0].t == OT::Reg && ops[1].t == OT::Reg {
                        if ops[0].reg == 5 && ops[1].reg == 4 {
                            st.ebp_o = st.esp_o;
                            st.rv[1] = -1;
                            continue;
                        }
                        if ops[0].reg == 4 && ops[1].reg == 5 {
                            st.esp_o = st.ebp_o;
                            continue;
                        }
                    }
                    if m == M::Leave {
                        if let Some(bo) = st.ebp_o {
                            st.rv[1] = sl_get(&st.sl, bo);
                            st.esp_o = Some(bo + 4);
                        } else {
                            st.esp_o = None;
                            st.rv[1] = -1;
                        }
                        st.ebp_o = None;
                        continue;
                    }
                    if matches!(m, M::Sub | M::Add) && ops[0].t == OT::Reg && ops[0].reg == 4 && ops[1].t == OT::Imm {
                        if let Some(eo) = st.esp_o.as_mut() {
                            let imm = s32(ops[1].imm) as i32;
                            *eo = if m == M::Sub { eo.wrapping_sub(imm) } else { eo.wrapping_add(imm) };
                        }
                        continue;
                    }
                    if m == M::Lea && ops[0].t == OT::Reg && ops[0].reg == 4 {
                        let mem = ops[1].mem;
                        if mem.index == RNONE && mem.base == 5 {
                            st.esp_o = st.ebp_o.map(|bo| bo.wrapping_add(s32(mem.disp) as i32));
                            continue;
                        }
                        if mem.index == RNONE && mem.base == 4 {
                            st.esp_o = st.esp_o.map(|eo| eo.wrapping_add(s32(mem.disp) as i32));
                            continue;
                        }
                        st.esp_o = None;
                        continue;
                    }
                    if m == M::Mov && ops[0].t == OT::Mem && ops[1].t == OT::Reg && ops[0].size == 4 {
                        let mem = ops[0].mem;
                        let ri = ops[1].reg;
                        if mem.index == RNONE && matches!(mem.seg, RNONE | 50 | 51) && matches!(mem.base, 4 | 5) {
                            let bo = if mem.base == 4 { st.esp_o } else { st.ebp_o };
                            if let Some(bo) = bo {
                                let off = bo.wrapping_add(s32(mem.disp) as i32);
                                if let Some(ci) = cs_idx(ri) {
                                    if st.rv[ci] == ri as i8 {
                                        sl_set(&mut st.sl, off, ri as i8);
                                        continue;
                                    }
                                }
                                sl_del(&mut st.sl, off);
                                if let Some(ci) = cs_idx(ri) {
                                    if st.rv[ci] == ri as i8 {
                                        cs_init_used = true;
                                    }
                                }
                                continue;
                            }
                        }
                    }
                    if m == M::Mov && ops[0].t == OT::Reg && ops[1].t == OT::Mem && ops[0].size == 4 {
                        let mem = ops[1].mem;
                        let ri = ops[0].reg;
                        if let Some(ci) = cs_idx(ri) {
                            if mem.index == RNONE && matches!(mem.seg, RNONE | 50 | 51) && matches!(mem.base, 4 | 5) {
                                let bo = if mem.base == 4 { st.esp_o } else { st.ebp_o };
                                if let Some(bo) = bo {
                                    st.rv[ci] = sl_get(&st.sl, bo.wrapping_add(s32(mem.disp) as i32));
                                    if ri == 5 {
                                        st.ebp_o = None;
                                    }
                                    continue;
                                }
                            }
                        }
                    }
                    for (ci, r) in [3u8, 5, 6, 7].iter().enumerate() {
                        if (rs & (1 << r)) != 0 && st.rv[ci] == *r as i8 {
                            cs_init_used = true;
                        }
                    }
                    if m == M::Call && !i.far {
                        st.esp_o = None;
                        st.rv = [-1, -1, -1, -1];
                        st.ebp_o = None;
                        st.sl.clear();
                    } else {
                        if (ws & (1 << 4)) != 0 {
                            st.esp_o = None;
                        }
                        if (ws & (1 << 5)) != 0 {
                            st.ebp_o = None;
                            st.rv[1] = -1;
                        }
                        for (ci, r) in [(0usize, 3u8), (2, 6), (3, 7)] {
                            if (ws & (1 << r)) != 0 {
                                st.rv[ci] = -1;
                            }
                        }
                    }
                }
                if matches!(nd.term, NT::Ret) {
                    ret_states.push((st.rv, st.esp_o));
                }
                for &sc in &nd.succ {
                    match &mut st_in[sc] {
                        None => {
                            st_in[sc] = Some(st.clone());
                            changed = true;
                        }
                        Some(old) => {
                            let mut mrv = old.rv;
                            for k in 0..4 {
                                if mrv[k] != st.rv[k] {
                                    mrv[k] = -1;
                                }
                            }
                            let mesp = if old.esp_o == st.esp_o { old.esp_o } else { None };
                            let mebp = if old.ebp_o == st.ebp_o { old.ebp_o } else { None };
                            let msl: Vec<(i32, i8)> = old.sl.iter().copied().filter(|x| st.sl.binary_search(x).is_ok()).collect();
                            if mrv != old.rv || mesp != old.esp_o || mebp != old.ebp_o || msl != old.sl {
                                old.rv = mrv;
                                old.esp_o = mesp;
                                old.ebp_o = mebp;
                                old.sl = msl;
                                changed = true;
                            }
                        }
                    }
                }
            }
        }
        self.ret_esp_ok = !ret_states.is_empty() && ret_states.iter().all(|&(_, eo)| eo == Some(0));
        self.saved_cs_local = !ret_states.is_empty()
            && !cs_init_used
            && !self.has_call_or_tail
            && ret_states.iter().all(|&(rv, eo)| rv == [3, 5, 6, 7] && eo == Some(0));
    }

    pub fn analyze(&mut self, cx: &mut Cx) -> R<()> {
        self.build(cx)?;
        if !cx.m.mid_hooks.is_empty() && self.seen.keys().any(|a| cx.m.mid_hooks.contains(a)) {
            return bad("mid_hook");
        }
        if cx.m.check_spin {
            for (&a, i) in &self.seen {
                if matches!(i.cls, Cls::Jcc(_)) {
                    if let Some(op) = i.ops.first() {
                        if op.t == OT::Imm {
                            let t = op.imm as u32;
                            if let Some(p) = self.seen.get(&t) {
                                if p.end() == a && matches!(p.mn, M::Cmp | M::Test) && p.ops.iter().any(|o| o.t == OT::Mem) {
                                    return bad("spin_wait");
                                }
                            }
                        }
                    }
                }
            }
        }
        self.check_supported()?;
        self.x87_decode()?;
        self.flags(cx.m.observe)?;
        self.x87_flow(cx, false)?;
        if !self.transparent && cx.x87sig(self.entry).unwrap_or((0, 0)) != self.sig {
            return bad("x87-sig-cycle");
        }
        if cx.m.slim_abi {
            self.analyze_gpr_abi(cx);
        }
        Ok(())
    }

    pub fn emit_body(&mut self, cx: &mut Cx, abi: Abi) -> R<Vec<u8>> {
        self.abi = abi;
        self.superopt = cx.m.superopt;
        self.c = Code::new(cx.m.g);
        if cx.m.obj {
            self.c.rel = Some(vec![]);
        }
        if let Some(&k) = cx.m.intr.get(&self.entry) {
            (self.has_sse, self.transparent, self.depth, self.sig) = (false, true, 0, (0, 0));
            emit_intrinsic(&mut self.c, k);
            self.ret_seq(cx, 0, Some(0))?;
            self.c.op(END);
            let (out, rel_base, hints) = self.c.finalize_locals(abi.param_map(), L_Q0, L_S, crate::sse::L_X, crate::sse::L_SA, crate::sse::L_DR);
            self.rel_base = rel_base;
            self.hints = hints;
            return Ok(out);
        }
        self.depth = 0;
        self.dispatch = self.irreducible || abi == Abi::Resume;
        self.shared_ret = None;
        self.cur = self.entry;
        let nin = self.sig.0;
        if nin > 0 {
            self.st_gget(cx, cx.m.g_st0);
            self.c.set(L_S + nin as u32 - 1);
            if nin == 2 {
                self.st_gget(cx, cx.m.g_st1);
                self.c.set(L_S);
            }
        }
        self.xmm_sets(cx);
        if cx.m.superopt && !cx.m.observe {
            self.analyze_stk_esp();
        }
        if self.has_sse {
            self.xmm_load_mask(cx, self.xmm_entry_load);
        }
        if self.has_std && self.df_unknown {
            self.c.i32(0);
            self.c.set(L_DF);
        }
        if self.flags_in != 0 {
            for &f in &FLAGS6 {
                if self.flags_in & f != 0 {
                    self.c.gget(cx.m.g_xb);
                    self.c.i32(flag_home(f));
                    self.c.op(ADD);
                    self.c.load(32, Some(0), false);
                    self.c.set(flag_local(f));
                }
            }
        }
        // Share the ABI_FULL return epilogue when >= 2 ret sites share (imm, depth)
        if !self.dispatch && abi == Abi::Full {
            let mut counts: Vec<((i64, i32), usize)> = vec![];
            for &n in &self.rpo_list {
                let nd = &self.nodes[n];
                if nd.kind == NK::Code && matches!(nd.term, NT::Ret) {
                    let last = nd.insns.last().unwrap();
                    let imm = last.ops.first().map(|o| o.imm).unwrap_or(0);
                    let rd = self.depth_after.get(&last.address).copied().unwrap_or(0);
                    let rk = (imm, rd);
                    if let Some(x) = counts.iter_mut().find(|x| x.0 == rk) {
                        x.1 += 1;
                    } else {
                        counts.push((rk, 1));
                    }
                }
            }
            if let Some(&(rk, cnt)) = counts.iter().max_by_key(|x| x.1) {
                if cnt >= 2 {
                    self.shared_ret = Some(rk);
                    if self.has_sse {
                        let mut first: Option<u8> = None;
                        let mut same = true;
                        for &n in &self.rpo_list {
                            let nd = &self.nodes[n];
                            if nd.kind == NK::Code && matches!(nd.term, NT::Ret) {
                                let last = nd.insns.last().unwrap();
                                let imm = last.ops.first().map(|o| o.imm).unwrap_or(0);
                                let rd = self.depth_after.get(&last.address).copied().unwrap_or(0);
                                if (imm, rd) == rk {
                                    let fm = self.xmm_dirty_at_ret.get(&last.address).copied().unwrap_or(0);
                                    if let Some(f) = first {
                                        if f != fm {
                                            same = false;
                                        }
                                    } else {
                                        first = Some(fm);
                                    }
                                }
                            }
                        }
                        self.shared_ret_xmm = if same { first } else { None };
                    } else {
                        self.shared_ret_xmm = Some(0);
                    }
                }
            }
        }
        if !self.dispatch {
            let r = self.rpo_list[0];
            if let Some((imm, rd)) = self.shared_ret {
                self.c.ops(&[BLOCK, 0x40]);
                self.ctx.push(CE::Ret(imm, rd));
                self.emit_tree(cx, r)?;
                self.ctx.pop();
                self.c.ops(&[UNREACHABLE, END]);
                self.depth = rd;
                self.ret_seq(cx, imm, Some(self.shared_ret_xmm.unwrap_or(0)))?;
                self.c.op(END);
            } else {
                self.emit_tree(cx, r)?;
                self.c.ops(&[UNREACHABLE, END]);
            }
        } else {
            let order = self.rpo_list.clone();
            // Resumable variant: L_PC is parameter k, stub k comes first (resume_stubs), then the blocks.
            let stubs = if abi == Abi::Resume { self.resume_stubs(cx)? } else { vec![] };
            self.pc_base = stubs.len();
            let nb = order.len() + stubs.len();
            if stubs.is_empty() {
                self.c.i32(0);
                self.c.set(L_PC);
            }
            self.c.ops(&[LOOP, 0x40]);
            for _ in 0..nb {
                self.c.ops(&[BLOCK, 0x40]);
            }
            self.c.get(L_PC);
            self.c.op(BR_TABLE);
            self.c.uleb(nb as u64 - 1);
            for k in 0..nb - 1 {
                self.c.uleb(k as u64);
            }
            self.c.uleb(nb as u64 - 1);
            for j in 0..nb {
                self.c.op(END);
                self.ctx.clear();
                self.ctx.push(CE::Dloop);
                for _ in 0..nb - 1 - j {
                    self.ctx.push(CE::Dblk);
                }
                if j < stubs.len() {
                    self.emit_resume_stub(cx, &stubs[j])?;
                } else {
                    self.emit_node(cx, order[j - stubs.len()])?;
                }
            }
            self.ctx.clear();
            self.c.ops(&[END, UNREACHABLE, END]);
        }
        let (out, rel_base, hints) = self.c.finalize_locals(abi.param_map(), L_Q0, L_S, crate::sse::L_X, crate::sse::L_SA, crate::sse::L_DR);
        self.rel_base = rel_base;
        self.hints = hints;
        Ok(out)
    }

    /// The return sites of `self.resume` this variant can resume at, in resume-index order: x87 nin 0 first, then 1
    /// (host/dispatch.c gives each group its x2w_renter_<nin>_<nout>). A site resumes like the code after its call:
    /// registers come from the parameters (Ctx), the callee's x87 result from G_ST0, live XMM from the Ctx home.
    /// A site where this function keeps its own x87 values across the call cannot resume (they lived in wasm locals).
    fn resume_stubs(&mut self, cx: &Cx) -> R<Vec<Stub>> {
        let mut call_at: FxHashMap<u32, Rc<Ins>> = FxHashMap::default();
        for &n in &self.rpo_list {
            if let Some(i) = self.nodes[n].insns.last() {
                if i.mn == M::Call && !i.far {
                    call_at.insert(i.end(), i.clone());
                }
            }
        }
        let mut out: Vec<Stub> = vec![];
        for &r in &self.resume {
            if r == self.entry {
                // A fragment (module.rs compile_var): the site is its entry; the prologue loaded what an entry takes.
                let nin = if self.transparent { 0 } else { self.sig.0 as u8 };
                out.push(Stub { r, call: r, node: self.rpo_list[0], depth: self.sig.0, nin, skip_xmm: true });
                continue;
            }
            let (Some(i), Some(&node)) = (call_at.get(&r), self.by_addr.get(&Key::A(r))) else { continue };
            if self.rpo[node] == UNSET || self.nodes[node].kind != NK::Code {
                continue;
            }
            let (_, nout) = self.call_x87.get(&i.address).copied().unwrap_or((0, 0));
            let depth = if self.transparent { 0 } else { self.depth_at.get(&r).copied().unwrap_or(0) };
            if !self.transparent && depth != nout {
                continue;
            }
            let target = if i.ops.first().is_some_and(|o| o.t == OT::Imm) { Some(i.ops[0].imm as u32) } else { None };
            let skip_xmm = target.map_or(false, |t| cx.m.no_sse.contains(&t) && cx.m.index.contains_key(&t));
            out.push(Stub { r, call: i.address, node, depth, nin: if self.transparent { 0 } else { nout as u8 }, skip_xmm });
        }
        if out.is_empty() {
            return bad("resume-no-sites");
        }
        out.sort_by_key(|s| (s.nin, s.r));
        self.resume = out.iter().map(|s| s.r).collect();
        self.resume_nin = out.iter().map(|s| s.nin).collect();
        Ok(out)
    }

    /// What emit_call_slow does after the call returns, minus the return-address check, then jump to the site's block.
    fn emit_resume_stub(&mut self, cx: &Cx, s: &Stub) -> R<()> {
        self.cur = s.call;
        self.depth = s.depth;
        if s.nin != 0 && s.r != self.entry {
            let l = self.st(0, Some(s.depth))?;
            self.st_gget(cx, cx.m.g_st0);
            self.c.set(l);
        }
        if self.has_sse && !s.skip_xmm && s.r != self.entry {
            let lm = self.xmm_live_after_call.get(&s.call).copied().unwrap_or_else(|| self.xu.iter().fold(0u8, |a, &r| a | (1u8 << r)));
            self.xmm_load_mask(cx, lm);
            if self.xmm_scalar_guard != 0 {
                self.c.i32(0);
                self.c.set(crate::x87::L_XDIRTY);
                self.xmm_dirty_marked = 0;
            }
        }
        self.c.i32((self.pc_base + self.rpo[s.node]) as i64);
        self.c.set(L_PC);
        let d = self.ctx_index(CE::Dloop)?;
        self.c.br(d, false);
        Ok(())
    }

    /// Call sites for the resumable variants (module.rs): (has an indirect call or jump, [(return site, direct target)],
    /// direct tail targets).
    /// The return sites of its calls (module.rs resume_roots).
    pub fn call_sites(&self) -> Vec<u32> {
        let mut calls = vec![];
        for &n in &self.rpo_list {
            for i in &self.nodes[n].insns {
                if i.mn == M::Call && !i.far {
                    calls.push(i.end());
                }
            }
        }
        calls.sort_unstable();
        calls.dedup();
        calls
    }

    pub fn compile(&mut self, cx: &mut Cx) -> R<Vec<u8>> {
        self.analyze(cx)?;
        self.emit_body(cx, Abi::Full)
    }
}

fn pk_name(k: PK) -> &'static str {
    match k {
        PK::Fcmp => "FCMP",
        PK::Sahf => "SAHF",
        PK::Cfk => "CFK",
        PK::Mul => "MUL",
        PK::Undef => "UNDEF",
        PK::Add => "ADD",
        PK::Adc => "ADC",
        PK::Sub => "SUB",
        PK::Sbb => "SBB",
        PK::Logic => "LOGIC",
        PK::Shl => "SHL",
        PK::Shr => "SHR",
        PK::Sar => "SAR",
        PK::Rol => "ROL",
        PK::Ror => "ROR",
        PK::Rc1 => "RC1",
        PK::Bt => "BT",
        PK::VarShift => "VARSHIFT",
        PK::Call => "CALL",
    }
}

/// Per-call-edge XMM summary for sound interprocedural XMM live-in / live-out propagation.
#[derive(Clone, Copy)]
pub struct XmmCallEdge {
    pub target: u32,
    pub is_tail: bool,
    pub pass_before: u8,
    pub rd_after: u8,
    pub pass_after: u8,
    pub later_call_pass: u8,
}

/// Compact Send summary produced by Phase 1 analysis for whole-module `no_sse` + `xmm_live_out` propagation.
#[derive(Clone)]
pub struct SseSummary {
    pub uses_sse: bool,
    pub has_indirect_or_ext: bool,
    pub local_rd_in: u8,
    pub direct_targets: Vec<u32>,
    pub xmm_calls: Vec<XmmCallEdge>,
    pub eax_local_read: bool,
    pub eax_survives_ret: bool,
    pub eax_pre_kill_calls: Vec<u32>,
}

/// Compact Send summary produced by Phase 1 analysis for whole-module slim ABI selection.
#[derive(Clone)]
#[allow(dead_code)]
pub struct AbiSummary {
    pub e: u32,
    pub ok: bool,
    pub gpr_writes: u8,
    pub has_store: bool,
    pub has_call_or_tail: bool,
    pub has_non_direct_call: bool,
    pub zero_cs_local: bool,
    pub ret_esp_ok: bool,
    pub saved_cs_local: bool,
    pub direct_callees: Vec<u32>,
    pub direct_tail_targets: Vec<u32>,
    pub direct_call_sites: Vec<(u32, u32)>,
    pub live_after_call: FxHashMap<u32, u8>,
}

impl FnCompiler {
    fn eax_entry_summary(&self) -> (bool, bool, Vec<u32>) {
        let mut eax_local_read = false;
        let mut eax_survives_ret = false;
        let mut pre_kill_calls = Vec::new();
        let mut seen: FxHashSet<usize> = FxHashSet::default();
        let mut stack = vec![self.rpo_list[0]];
        while let Some(n) = stack.pop() {
            if !seen.insert(n) {
                continue;
            }
            let nd = &self.nodes[n];
            match nd.kind {
                NK::Trap(_) => continue,
                NK::Tail(Some(t)) => {
                    pre_kill_calls.push(t);
                    eax_survives_ret = true;
                    continue;
                }
                NK::Tail(None) => {
                    eax_local_read = true;
                    eax_survives_ret = true;
                    continue;
                }
                NK::Code => {}
            }
            let mut killed = false;
            for i in &nd.insns {
                if i.mn == M::Call {
                    if !i.far && i.ops.first().is_some_and(|o| o.t == OT::Imm) {
                        pre_kill_calls.push(i.ops[0].imm as u32);
                    } else {
                        eax_local_read = true;
                        eax_survives_ret = true;
                        killed = true;
                        break;
                    }
                    continue;
                }
                if self.x87s.get(&i.address).is_some_and(|xs| matches!(xs.op, XOp::FnstswAx)) {
                    killed = true;
                    break;
                }
                let (rs, ks, _, _) = self.insn_gpr_rw(i);
                if rs & 1 != 0 {
                    eax_local_read = true;
                    killed = true;
                    break;
                }
                if ks & 1 != 0 {
                    killed = true;
                    break;
                }
            }
            if killed {
                continue;
            }
            match nd.term {
                NT::Ret => eax_survives_ret = true,
                NT::Tail(t) => {
                    pre_kill_calls.push(t);
                    eax_survives_ret = true;
                }
                NT::Ijmp | NT::DSwitch(_) => {
                    eax_local_read = true;
                    eax_survives_ret = true;
                }
                NT::Trap | NT::Unset => {}
                NT::Goto | NT::GotoCond | NT::Cond | NT::Switch(_) => {
                    stack.extend(nd.succ.iter().copied());
                }
            }
        }
        (eax_local_read, eax_survives_ret, pre_kill_calls)
    }

    pub fn sse_summary(&self) -> SseSummary {
        let (eax_local_read, eax_survives_ret, eax_pre_kill_calls) = self.eax_entry_summary();
        let mut uses_sse = false;
        let mut has_indirect_or_ext = false;
        let mut direct_targets = Vec::new();
        for &n in &self.rpo_list {
            let nd = &self.nodes[n];
            match nd.kind {
                NK::Tail(Some(t)) => direct_targets.push(t),
                NK::Tail(None) => {
                    uses_sse = true;
                    has_indirect_or_ext = true;
                }
                NK::Trap(_) => {}
                NK::Code => {
                    for i in &nd.insns {
                        if crate::sse::is_sse(i) && !i.is_string() {
                            uses_sse = true;
                        }
                        if i.mn == M::Call && !i.far {
                            if i.ops[0].t == OT::Imm {
                                direct_targets.push(i.ops[0].imm as u32);
                            } else {
                                uses_sse = true;
                                has_indirect_or_ext = true;
                            }
                        }
                    }
                    match nd.term {
                        NT::Tail(t) => direct_targets.push(t),
                        NT::Ijmp | NT::DSwitch(_) => {
                            uses_sse = true;
                            has_indirect_or_ext = true;
                        }
                        _ => {}
                    }
                }
            }
        }
        if !uses_sse {
            let mut xmm_calls = Vec::new();
            for &n in &self.rpo_list {
                let nd = &self.nodes[n];
                match nd.kind {
                    NK::Tail(Some(t)) => xmm_calls.push(XmmCallEdge {
                        target: t,
                        is_tail: true,
                        pass_before: 0xff,
                        rd_after: 0,
                        pass_after: 0xff,
                        later_call_pass: 0,
                    }),
                    NK::Code => {
                        let call_cnt = nd.insns.iter().filter(|i| i.mn == M::Call && !i.far).count();
                        let has_multi_or_succ = call_cnt > 1 || !nd.succ.is_empty();
                        for i in &nd.insns {
                            if i.mn == M::Call && !i.far && i.ops[0].t == OT::Imm {
                                xmm_calls.push(XmmCallEdge {
                                    target: i.ops[0].imm as u32,
                                    is_tail: false,
                                    pass_before: 0xff,
                                    rd_after: 0,
                                    pass_after: 0xff,
                                    later_call_pass: if has_multi_or_succ { 0xff } else { 0 },
                                });
                            }
                        }
                        if let NT::Tail(t) = nd.term {
                            xmm_calls.push(XmmCallEdge {
                                target: t,
                                is_tail: true,
                                pass_before: 0xff,
                                rd_after: 0,
                                pass_after: 0xff,
                                later_call_pass: 0,
                            });
                        }
                    }
                    _ => {}
                }
            }
            return SseSummary {
                uses_sse,
                has_indirect_or_ext,
                local_rd_in: 0,
                direct_targets,
                xmm_calls,
                eax_local_read,
                eax_survives_ret,
                eax_pre_kill_calls,
            };
        }
        let nn = self.nodes.len();
        let entry = self.rpo_list[0];
        let mut f_in = vec![0u8; nn];
        let mut f_out = vec![0u8; nn];
        f_in[entry] = 0xff;
        let mut changed = true;
        while changed {
            changed = false;
            for &n in &self.rpo_list {
                let mut p = f_in[n];
                if matches!(self.nodes[n].kind, NK::Code) {
                    for i in &self.nodes[n].insns {
                        if crate::sse::is_sse(i) && !i.is_string() {
                            let (_, k_m, _) = Self::xmm_inst_rkw(i);
                            p &= !k_m;
                        }
                    }
                }
                if p != f_out[n] {
                    f_out[n] = p;
                    changed = true;
                }
                for &s in &self.nodes[n].succ {
                    let ns = f_in[s] | p;
                    if ns != f_in[s] {
                        f_in[s] = ns;
                        changed = true;
                    }
                }
            }
        }
        let mut rd_in = vec![0u8; nn];
        let mut pe_in = vec![0u8; nn];
        let mut pc_in = vec![0u8; nn];
        changed = true;
        while changed {
            changed = false;
            for &n in self.rpo_list.iter().rev() {
                let nd = &self.nodes[n];
                let mut r = 0u8;
                let mut pe = 0u8;
                let mut pc = 0u8;
                for &s in &nd.succ {
                    r |= rd_in[s];
                    pe |= pe_in[s];
                    pc |= pc_in[s];
                }
                match nd.kind {
                    NK::Tail(Some(_)) => {
                        pe = 0xff;
                        pc = 0xff;
                    }
                    NK::Tail(None) => {
                        pe = 0xff;
                        pc = 0xff;
                    }
                    NK::Trap(_) => {}
                    NK::Code => {
                        match nd.term {
                            NT::Ret => pe = 0xff,
                            NT::Tail(_) => {
                                pe = 0xff;
                                pc = 0xff;
                            }
                            NT::Ijmp | NT::DSwitch(_) => {
                                pe = 0xff;
                                pc = 0xff;
                            }
                            _ => {}
                        }
                        for i in nd.insns.iter().rev() {
                            if crate::sse::is_sse(i) && !i.is_string() {
                                let (r_m, k_m, _) = Self::xmm_inst_rkw(i);
                                r = (r & !k_m) | r_m;
                                pe &= !k_m;
                                pc &= !k_m;
                            } else if i.mn == M::Call && !i.far {
                                pc = 0xff;
                            }
                        }
                    }
                }
                if r != rd_in[n] || pe != pe_in[n] || pc != pc_in[n] {
                    rd_in[n] = r;
                    pe_in[n] = pe;
                    pc_in[n] = pc;
                    changed = true;
                }
            }
        }
        let mut xmm_calls = Vec::new();
        for &n in &self.rpo_list {
            let nd = &self.nodes[n];
            match nd.kind {
                NK::Tail(Some(t)) => xmm_calls.push(XmmCallEdge {
                    target: t,
                    is_tail: true,
                    pass_before: f_in[n],
                    rd_after: 0,
                    pass_after: 0xff,
                    later_call_pass: 0,
                }),
                NK::Code => {
                    let mut p_bef: Vec<u8> = Vec::with_capacity(nd.insns.len());
                    let mut p = f_in[n];
                    for i in &nd.insns {
                        p_bef.push(p);
                        if crate::sse::is_sse(i) && !i.is_string() {
                            let (_, k_m, _) = Self::xmm_inst_rkw(i);
                            p &= !k_m;
                        }
                    }
                    let mut r = 0u8;
                    let mut pe = 0u8;
                    let mut pc = 0u8;
                    for &s in &nd.succ {
                        r |= rd_in[s];
                        pe |= pe_in[s];
                        pc |= pc_in[s];
                    }
                    match nd.term {
                        NT::Ret => pe = 0xff,
                        NT::Tail(t) => {
                            xmm_calls.push(XmmCallEdge {
                                target: t,
                                is_tail: true,
                                pass_before: p,
                                rd_after: 0,
                                pass_after: 0xff,
                                later_call_pass: 0,
                            });
                            pe = 0xff;
                            pc = 0xff;
                        }
                        NT::Ijmp | NT::DSwitch(_) => {
                            pe = 0xff;
                            pc = 0xff;
                        }
                        _ => {}
                    }
                    for (idx, i) in nd.insns.iter().enumerate().rev() {
                        if crate::sse::is_sse(i) && !i.is_string() {
                            let (r_m, k_m, _) = Self::xmm_inst_rkw(i);
                            r = (r & !k_m) | r_m;
                            pe &= !k_m;
                            pc &= !k_m;
                        } else if i.mn == M::Call && !i.far {
                            if i.ops[0].t == OT::Imm {
                                xmm_calls.push(XmmCallEdge {
                                    target: i.ops[0].imm as u32,
                                    is_tail: false,
                                    pass_before: p_bef[idx],
                                    rd_after: r,
                                    pass_after: pe,
                                    later_call_pass: pc,
                                });
                            }
                            pc = 0xff;
                        }
                    }
                }
                _ => {}
            }
        }
        SseSummary {
            uses_sse,
            has_indirect_or_ext,
            local_rd_in: rd_in[entry],
            direct_targets,
            xmm_calls,
            eax_local_read,
            eax_survives_ret,
            eax_pre_kill_calls,
        }
    }

    pub fn abi_summary(&self) -> AbiSummary {
        AbiSummary {
            e: self.entry,
            ok: true,
            gpr_writes: self.gpr_writes,
            has_store: self.has_store,
            has_call_or_tail: self.has_call_or_tail,
            has_non_direct_call: self.has_non_direct_call,
            zero_cs_local: self.zero_cs_local,
            ret_esp_ok: self.ret_esp_ok,
            saved_cs_local: self.saved_cs_local,
            direct_callees: self.direct_callees.clone(),
            direct_tail_targets: self.direct_tail_targets.clone(),
            direct_call_sites: self.direct_call_sites.clone(),
            live_after_call: self.live_after_call.clone(),
        }
    }
}

/// Phase 1: analyze one function (with foreign-exit retry).
pub fn analyze_fn(cx: &mut Cx, e: u32) -> Result<FnCompiler, (Unsup, usize)> {
    if cx.m.c_only.contains(&e) {
        return Err((Unsup(vec!["c_only".into()]), 0));
    }
    let mut fc = FnCompiler::new(cx, e, false);
    match fc.analyze(cx) {
        Ok(()) => Ok(fc),
        Err(ex) => {
            let ninsn = fc.ninsn;
            if ex.0.iter().any(|s| s == "mid_hook" || s == "spin_wait") {
                return Err((ex, ninsn));
            }
            let mut fc2 = FnCompiler::new(cx, e, true);
            if fc2.build(cx).is_err() {
                return Err((ex, ninsn));
            }
            if fc2.foreign_targets.is_empty() {
                return Err((ex, ninsn));
            }
            if cx.m.obj && !fc2.foreign_targets.iter().all(|t| cx.m.index.contains_key(t)) {
                return Err((ex, ninsn));
            }
            let mut fc3 = FnCompiler::new(cx, e, true);
            match fc3.analyze(cx) {
                Ok(()) => Ok(fc3),
                Err(_) => Err((ex, ninsn)),
            }
        }
    }
}

/// (FnCompiler, body). Retries with foreign jumps as tail exits when the inlined body is unsupported.
pub fn compile_fn(cx: &mut Cx, e: u32) -> Result<(FnCompiler, Vec<u8>), (Unsup, usize)> {
    let mut fc = analyze_fn(cx, e)?;
    let abi = cx.m.abi.get(&e).copied().unwrap_or(Abi::Full);
    match fc.emit_body(cx, abi) {
        Ok(b) => Ok((fc, b)),
        Err(ex) => {
            let ninsn = fc.ninsn;
            Err((ex, ninsn))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::front::decode_at;

    fn decode_block(base: u32, code: &[u8]) -> (Node, FxHashMap<u32, Xs>) {
        let mut insns = Vec::new();
        let mut x87s = FxHashMap::default();
        let mut off = 0usize;
        while off < code.len() {
            let va = base + off as u32;
            let ins = decode_at(code, base, va).expect("valid x86 test insn");
            let len = ins.size as usize;
            if let Some(xs) = x87_sem(&ins).expect("x87_sem") {
                x87s.insert(va, xs);
            }
            insns.push(Rc::new(ins));
            off += len;
        }
        (
            Node { kind: NK::Code, start: Some(base), insns, succ: vec![], term: NT::Ret, fall: None },
            x87s,
        )
    }

    #[test]
    fn unknown_ret_sees_direct_st_consumer_call() {
        // Exact mafia2.exe!0x18b8d50 pattern: call edx; call _CIsqrt (1,1); fstp [esp+0xc]
        let base = 0x1000u32;
        let sqrt_va = 0x2000u32;
        let rel = (sqrt_va as i32 - (base as i32 + 2 + 5)).to_le_bytes();
        let mut code = vec![0xFF, 0xD2, 0xE8];
        code.extend_from_slice(&rel);
        code.extend_from_slice(&[0xD9, 0x5C, 0x24, 0x0C]); // fstp dword ptr [esp+0xc]
        let (node, x87s) = decode_block(base, &code);
        let nodes = [node];
        let sig = |t: u32, _: bool| (t == sqrt_va).then_some((1, 1));
        assert_eq!(FnCompiler::unknown_ret_in(&nodes, &x87s, 0, 0, 0, sig), 1);

        // Same with _ftol2_sse (1,0) and no subsequent x87 op.
        let mut code2 = vec![0xFF, 0xD2, 0xE8];
        code2.extend_from_slice(&rel);
        code2.extend_from_slice(&[0x89, 0x04, 0x24]); // mov [esp], eax
        let (node2, x87s2) = decode_block(base, &code2);
        let sig_ftol = |t: u32, _: bool| (t == sqrt_va).then_some((1, 0));
        assert_eq!(FnCompiler::unknown_ret_in(&[node2], &x87s2, 0, 0, 0, sig_ftol), 1);
    }

    #[test]
    fn unknown_ret_preserves_e49bba7_and_tracks_known_sig_delta() {
        // e49bba7 (0x174a4d0): call edx; call eax; fstp [esi] -> only second indirect call gets ST0.
        let base = 0x1000u32;
        let (node, x87s) = decode_block(base, &[0xFF, 0xD2, 0xFF, 0xD0, 0xD9, 0x1E]);
        let nodes = [node];
        let none = |_: u32, _: bool| None;
        assert_eq!(FnCompiler::unknown_ret_in(&nodes, &x87s, 0, 0, 0, none), 0);
        assert_eq!(FnCompiler::unknown_ret_in(&nodes, &x87s, 0, 1, 0, none), 1);

        // call edx; call get_float (0,1); fstp [esp] -> fstp consumes get_float, NOT call edx.
        let gf_va = 0x3000u32;
        let rel = (gf_va as i32 - (base as i32 + 2 + 5)).to_le_bytes();
        let mut code = vec![0xFF, 0xD2, 0xE8];
        code.extend_from_slice(&rel);
        code.extend_from_slice(&[0xD9, 0x1C, 0x24]); // fstp dword ptr [esp]
        let (n_fstp, x_fstp) = decode_block(base, &code);
        let sig_gf = |t: u32, _: bool| (t == gf_va).then_some((0, 1));
        assert_eq!(FnCompiler::unknown_ret_in(&[n_fstp], &x_fstp, 0, 0, 0, sig_gf), 0);

        // call edx; call get_float (0,1); faddp -> faddp needs 2, so call edx must return ST0.
        let mut code_add = vec![0xFF, 0xD2, 0xE8];
        code_add.extend_from_slice(&rel);
        code_add.extend_from_slice(&[0xDE, 0xC1]); // faddp st(1), st(0)
        let (n_add, x_add) = decode_block(base, &code_add);
        assert_eq!(FnCompiler::unknown_ret_in(&[n_add], &x_add, 0, 0, 0, sig_gf), 1);

        // Pre-existing depth d=1: call edx; call _CIsqrt (1,1); fstp [esp] -> 0; with faddp -> 1.
        let sig_sqrt = |t: u32, _: bool| (t == gf_va).then_some((1, 1));
        let (n_d1_fstp, x_d1_fstp) = decode_block(base, &code);
        assert_eq!(FnCompiler::unknown_ret_in(&[n_d1_fstp], &x_d1_fstp, 0, 0, 1, sig_sqrt), 0);
        let (n_d1_add, x_d1_add) = decode_block(base, &code_add);
        assert_eq!(FnCompiler::unknown_ret_in(&[n_d1_add], &x_d1_add, 0, 0, 1, sig_sqrt), 1);
    }

    #[test]
    fn unknown_ret_handles_tail_st_consumer() {
        let base = 0x1000u32;
        let tail_va = 0x4000u32;
        let (mut node, x87s) = decode_block(base, &[0xFF, 0xD2]); // call edx
        node.term = NT::Tail(tail_va);
        let sig = |t: u32, is_tail: bool| (t == tail_va && is_tail).then_some((1, 0));
        assert_eq!(FnCompiler::unknown_ret_in(&[node], &x87s, 0, 0, 0, sig), 1);
        let (mut node_opaque, x87s2) = decode_block(base, &[0xFF, 0xD2]);
        node_opaque.term = NT::Tail(tail_va);
        assert_eq!(FnCompiler::unknown_ret_in(&[node_opaque], &x87s2, 0, 0, 0, |_, _| None), 0);
    }

    #[test]
    fn unknown_ret_walks_forward_diamonds_and_rejects_partial_arms() {
        // Exact PhysXCore!0x10023bf0 / mafia2!0x00c1fb70 pattern:
        // n0: call edx; fild [esp+0xc]; jge n2   (succ = [1, 2])
        // n1: fadd dword ptr [0x1000]            (succ = [2])
        // n2: fmulp st(1), st(0)
        let (mut n0, mut x87s) = decode_block(0x1000, &[0xFF, 0xD2, 0xDB, 0x44, 0x24, 0x0C]);
        let (mut n1, x1) = decode_block(0x1010, &[0xD8, 0x05, 0x00, 0x10, 0x00, 0x00]);
        let (n2, x2) = decode_block(0x1020, &[0xDE, 0xC9]); // fmulp st(1), st(0)
        x87s.extend(x1);
        x87s.extend(x2);
        n0.term = NT::Cond;
        n0.succ = vec![1, 2];
        n1.term = NT::Goto;
        n1.succ = vec![2];
        assert_eq!(FnCompiler::unknown_ret_in(&[n0, n1, n2], &x87s, 0, 0, 0, |_, _| None), 1);

        // If one arm returns without reading ST0, must conservatively return 0.
        let (mut b0, mut bx) = decode_block(0x2000, &[0xFF, 0xD2]);
        let (b1, bx1) = decode_block(0x2010, &[0xD9, 0x1C, 0x24]); // fstp [esp]
        let (b2, _) = decode_block(0x2020, &[0xC3]); // ret
        bx.extend(bx1);
        b0.term = NT::Cond;
        b0.succ = vec![1, 2];
        assert_eq!(FnCompiler::unknown_ret_in(&[b0, b1, b2], &bx, 0, 0, 0, |_, _| None), 0);
    }

    #[test]
    fn clean_tail_ret_detects_call_epilogue_ret_only() {
        // APEX_Destructible!0x10892600 epilogue: call edx; pop esi; pop ecx; ret 0x10
        let (n_tail, x_tail) = decode_block(0x1000, &[0xFF, 0xD2, 0x5E, 0x59, 0xC2, 0x10, 0x00]);
        assert!(FnCompiler::clean_tail_ret(&[n_tail], &x_tail, 0, 0));

        // Intervening x87 op -> NOT a clean tail pass-through.
        let (n_x87, x_x87) = decode_block(0x1000, &[0xFF, 0xD2, 0xD9, 0xEE, 0xC3]); // call edx; fldz; ret
        assert!(!FnCompiler::clean_tail_ret(&[n_x87], &x_x87, 0, 0));

        // Intervening second call -> NOT a clean tail pass-through.
        let (n_call, x_call) = decode_block(0x1000, &[0xFF, 0xD2, 0xFF, 0xD0, 0xC3]); // call edx; call eax; ret
        let nodes_call = [n_call];
        assert!(!FnCompiler::clean_tail_ret(&nodes_call, &x_call, 0, 0));
        assert!(FnCompiler::clean_tail_ret(&nodes_call, &x_call, 0, 1));
    }

    fn dummy_fc_from_bytes(code: &[u8]) -> FnCompiler {
        let (node, x87s) = decode_block(0x1000, code);
        let cfg = ModCfg::census();
        let im = Image {
            base: 0,
            img: vec![],
            exec_ranges: vec![],
            t0: 0,
            t1: 0,
            iat: Default::default(),
            live: Default::default(),
            ata: vec![],
            funcs: Default::default(),
            real: vec![],
            call_sites: std::sync::OnceLock::new(),
        };
        let cx = Cx::new(&im, cfg);
        let mut fc = FnCompiler::new(&cx, 0x1000, false);
        fc.nodes = vec![node];
        fc.rpo_list = vec![0];
        fc.x87s = x87s;
        fc
    }

    #[test]
    fn snippet_stack_safety_catches_push_then_read_ret_slot() {
        // push esi; mov eax, [esp+4]; pop esi; ret -> [esp+4] aliases [entry_esp]!
        let fc = dummy_fc_from_bytes(&[0x56, 0x8B, 0x44, 0x24, 0x04, 0x5E, 0xC3]);
        let (has_stack_store, reads_ret, uses_esp) = fc.snippet_stack_safety();
        assert!(!has_stack_store);
        assert!(reads_ret, "push + mov [esp+4] reads [entry_esp]");
        assert!(uses_esp);

        // push esi; mov ax, word ptr [esp+3]; pop esi; ret -> straddles [entry_esp]!
        let fc_straddle = dummy_fc_from_bytes(&[0x56, 0x66, 0x8B, 0x44, 0x24, 0x03, 0x5E, 0xC3]);
        assert!(fc_straddle.snippet_stack_safety().1, "straddling word read hits [entry_esp]");

        // push ecx; mov al, byte ptr [esp+3]; pop ecx; ret -> byte 3 of pushed ecx (safe!)
        let fc_safe_byte = dummy_fc_from_bytes(&[0x51, 0x8A, 0x44, 0x24, 0x03, 0x59, 0xC3]);
        let (s, r, u) = fc_safe_byte.snippet_stack_safety();
        assert!(!s && !r && u);
    }

    #[test]
    fn snippet_stack_safety_catches_unbalanced_pop_and_lea_esp() {
        // pop eax; push eax; ret -> pops [entry_esp] directly!
        let fc_pop = dummy_fc_from_bytes(&[0x58, 0x50, 0xC3]);
        let (_, reads_ret, uses_esp) = fc_pop.snippet_stack_safety();
        assert!(reads_ret, "unbalanced pop at entry_esp reads return address");
        assert!(uses_esp);

        // lea eax, [esp+4]; mov [eax-4], ecx; ret -> derived stack pointer can overwrite [entry_esp]!
        let fc_lea = dummy_fc_from_bytes(&[0x8D, 0x44, 0x24, 0x04, 0x89, 0x48, 0xFC, 0xC3]);
        let (has_stack_store, reads_ret, uses_esp) = fc_lea.snippet_stack_safety();
        assert!(has_stack_store, "lea [esp+4] must conservatively set has_stack_store");
        assert!(reads_ret);
        assert!(uses_esp);
    }

    #[test]
    fn snippet_stack_safety_preserves_fast_leaf_elision() {
        // push esi; mov eax, [esp+8]; pop esi; ret -> balanced push/pop + caller arg1 (safe!)
        let fc_arg = dummy_fc_from_bytes(&[0x56, 0x8B, 0x44, 0x24, 0x08, 0x5E, 0xC3]);
        let (has_stack_store, reads_ret, uses_esp) = fc_arg.snippet_stack_safety();
        assert!(!has_stack_store && !reads_ret && uses_esp);

        // fld dword ptr [ecx]; fstp dword ptr [eax]; ret -> pure register leaf (skip_esp eligible!)
        let fc_reg = dummy_fc_from_bytes(&[0xD9, 0x01, 0xD9, 0x18, 0xC3]);
        let (has_stack_store, reads_ret, uses_esp) = fc_reg.snippet_stack_safety();
        assert!(!has_stack_store && !reads_ret && !uses_esp);
    }

    #[test]
    fn analyze_stk_esp_detects_escape_and_non_escape() {
        // sub esp, 0x20; mov [esp+0x10], eax; mov eax, [esp+0x10]; add esp, 0x20; ret -> non-escaping leaf
        let mut fc_ok = dummy_fc_from_bytes(&[
            0x83, 0xEC, 0x20, 0x89, 0x44, 0x24, 0x10, 0x8B, 0x44, 0x24, 0x10, 0x83, 0xC4, 0x20, 0xC3,
        ]);
        fc_ok.analyze_stk_esp();
        assert!(fc_ok.stk_no_escape);
        assert_eq!(fc_ok.stk_esp_in, vec![Some(0)]);

        // sub esp, 0x20; lea ecx, [esp+0x10]; mov [ecx], edx; add esp, 0x20; ret -> ESP escapes!
        let mut fc_esc = dummy_fc_from_bytes(&[
            0x83, 0xEC, 0x20, 0x8D, 0x4C, 0x24, 0x10, 0x89, 0x11, 0x83, 0xC4, 0x20, 0xC3,
        ]);
        fc_esc.analyze_stk_esp();
        assert!(!fc_esc.stk_no_escape);
    }

    #[test]
    fn stk_prescan_and_partial_overlap_invalidation() {
        // sub esp, 0x20; mov [esp+0x10], eax; mov word ptr [esp+0x10], dx; mov eax, [esp+0x10]; add esp, 0x20; ret
        let mut fc = dummy_fc_from_bytes(&[
            0x83, 0xEC, 0x20, // sub esp, 0x20
            0x89, 0x44, 0x24, 0x10, // mov [esp+0x10], eax
            0x66, 0x89, 0x54, 0x24, 0x10, // mov word [esp+0x10], dx
            0x8B, 0x44, 0x24, 0x10, // mov eax, [esp+0x10]
            0x83, 0xC4, 0x20, // add esp, 0x20
            0xC3,
        ]);
        let insns = fc.nodes[0].insns.clone();
        fc.stk_active = true;
        // Simulate storing [esp+0x10] then executing the 16-bit partial overwrite: cache entry MUST be evicted!
        fc.stk_pending_store = Some(StkEntry { disp: 0x10, size: 4, kind: StkKind::I32, local: L_STK_I32, age: 0 });
        fc.stk_update_after_insn(&insns[1]);
        assert_eq!(fc.stk_cache.len(), 1);
        fc.stk_update_after_insn(&insns[2]);
        assert!(fc.stk_cache.is_empty(), "16-bit write to [esp+0x10] must evict 32-bit cached [esp+0x10]");

        // Pre-scan must NOT mark [esp+0x10] hot across the partial overwrite, MUST mark clean reuse hot!
        let hot_partial = fc.stk_prescan_hot(&insns, insns.len(), None);
        assert!(hot_partial.is_empty());

        // Clean reuse: mov [esp+0x10], eax; mov ecx, [esp+0x10]; ret -> hot!
        let fc_reuse = dummy_fc_from_bytes(&[0x89, 0x44, 0x24, 0x10, 0x8B, 0x4C, 0x24, 0x10, 0xC3]);
        let hot_ok = fc_reuse.stk_prescan_hot(&fc_reuse.nodes[0].insns, 2, None);
        assert!(hot_ok.contains(&(0, 0x10)));
    }

    #[test]
    fn xmm_scalar_f32_promotes_pure_scalar_and_guards_partial_dirty() {
        // n0: test eax, eax; jz n2 (succ = [1, 2])
        // n1: movss xmm0, [esi]; movaps xmm1, xmm0; addss xmm1, [esi+4]; movss [edi], xmm1 (succ = [2])
        // n2: ret
        let (mut n0, _) = decode_block(0x1000, &[0x85, 0xC0, 0x74, 0x14]);
        let (mut n1, _) = decode_block(
            0x1004,
            &[
                0xF3, 0x0F, 0x10, 0x06, // movss xmm0, [esi]
                0x0F, 0x28, 0xC8, // movaps xmm1, xmm0
                0xF3, 0x0F, 0x58, 0x4E, 0x04, // addss xmm1, [esi+4]
                0xF3, 0x0F, 0x11, 0x0F, // movss [edi], xmm1
            ],
        );
        let (n2, _) = decode_block(0x1018, &[0xC3]);
        n0.term = NT::Cond;
        n0.succ = vec![1, 2];
        n1.term = NT::Goto;
        n1.succ = vec![2];
        let mut cfg = ModCfg::census();
        cfg.superopt = true;
        let im = Image {
            base: 0,
            img: vec![],
            exec_ranges: vec![],
            t0: 0,
            t1: 0,
            iat: Default::default(),
            live: Default::default(),
            ata: vec![],
            funcs: Default::default(),
            real: vec![],
            call_sites: std::sync::OnceLock::new(),
        };
        let cx = Cx::new(&im, cfg);
        let mut fc = FnCompiler::new(&cx, 0x1000, false);
        fc.nodes = vec![n0, n1, n2];
        fc.rpo_list = vec![0, 1, 2];
        fc.xmm_sets(&cx);
        // Both xmm0 and xmm1 are promoted to scalar f32 AND guarded by L_XDIRTY (since n0->n2 skips n1)!
        assert_eq!(fc.xmm_scalar_f32, 0b11, "xmm0 & xmm1 must promote to scalar f32");
        assert_eq!(fc.xmm_scalar_guard, 0b11, "partial-dirty xmm0 & xmm1 must use L_XDIRTY guard");

        // Packed op `addps xmm0, xmm1` must block promotion of both xmm0 and xmm1.
        let (np, _) = decode_block(0x2000, &[0xF3, 0x0F, 0x10, 0x06, 0x0F, 0x58, 0xC1, 0xC3]);
        let mut fc_p = FnCompiler::new(&cx, 0x2000, false);
        fc_p.nodes = vec![np];
        fc_p.rpo_list = vec![0];
        fc_p.xmm_sets(&cx);
        assert_eq!(fc_p.xmm_scalar_f32, 0, "packed addps must prevent scalar f32 promotion");
    }
}
