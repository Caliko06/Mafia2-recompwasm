//! SSE1/SSE2: XMM registers as v128 locals, packed ops as native SIMD128 (port of x2w_sse.py).
use crate::fc::*;
use crate::front::*;
use crate::wasm::*;
use iced_x86::Mnemonic as M;
use std::sync::OnceLock;

pub const L_X: u32 = 43;
pub const L_VA: u32 = 51;
pub const L_VB: u32 = 52;
pub const L_VR: u32 = 53;
pub const L_OLD: u32 = L_VR + 1;
const L_MEM: u32 = L_OLD + 8;
const N_MEM: u32 = 16;
pub const L_SA: u32 = L_MEM + N_MEM;
pub const L_SB: u32 = L_SA + 1;
pub const L_SR: u32 = L_SA + 2;
/// Scalar-f32 promoted XMM0..7 locals (avoids v128 extract_lane/replace_lane partial-register stalls).
pub const L_XF: u32 = L_SA + 3;
pub const L_DR: u32 = L_XF + 8;
#[allow(dead_code)]
pub const N_V: u32 = L_SA - L_X;
#[allow(dead_code)]
pub const N_F32: u32 = L_DR - L_SA;
#[allow(dead_code)]
pub const N_F64X: u32 = 1;

const CMPP: [&str; 8] = ["eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord"];

const MOV128: &[&str] = &["movaps", "movups", "movapd", "movupd", "movdqa", "movdqu", "movntps", "movntpd", "movntdq", "lddqu"];
const IOPS: &[(&str, u32)] = &[
    ("paddb", 0x6e), ("paddw", 0x8e), ("paddd", 0xae), ("paddq", 0xce), ("psubb", 0x71), ("psubw", 0x91), ("psubd", 0xb1),
    ("psubq", 0xd1), ("paddsb", 0x6f), ("paddusb", 0x70), ("psubsb", 0x72), ("psubusb", 0x73), ("paddsw", 0x8f),
    ("paddusw", 0x90), ("psubsw", 0x92), ("psubusw", 0x93), ("pcmpeqb", 0x23), ("pcmpgtb", 0x27), ("pcmpeqw", 0x2d),
    ("pcmpgtw", 0x31), ("pcmpeqd", 0x37), ("pcmpgtd", 0x3b), ("pmullw", 0x95), ("pminsw", 0x96), ("pmaxsw", 0x98),
    ("pminub", 0x77), ("pmaxub", 0x79), ("pavgb", 0x7b), ("pavgw", 0x9b), ("packsswb", 0x65), ("packuswb", 0x66),
    ("packssdw", 0x85), ("pmaddwd", 0xba),
    ("andps", 0x4e), ("andpd", 0x4e), ("pand", 0x4e), ("orps", 0x50), ("orpd", 0x50), ("por", 0x50),
    ("xorps", 0x51), ("xorpd", 0x51), ("pxor", 0x51),
];
const SHIFT: &[(&str, u32, u32)] = &[
    ("psllw", 0x8b, 16), ("pslld", 0xab, 32), ("psllq", 0xcb, 64), ("psrlw", 0x8d, 16), ("psrld", 0xad, 32),
    ("psrlq", 0xcd, 64), ("psraw", 0x8c, 16), ("psrad", 0xac, 32),
];
const UNPCK: &[(&str, u32, u32)] = &[
    ("unpcklps", 4, 0), ("unpckhps", 4, 1), ("unpcklpd", 8, 0), ("unpckhpd", 8, 1),
    ("punpcklbw", 1, 0), ("punpckhbw", 1, 1), ("punpcklwd", 2, 0), ("punpckhwd", 2, 1),
    ("punpckldq", 4, 0), ("punpckhdq", 4, 1), ("punpcklqdq", 8, 0), ("punpckhqdq", 8, 1),
];
const OTHER: &[&str] = &[
    "movss", "movsd", "movlps", "movlpd", "movhps", "movhpd", "movhlps", "movlhps", "movd", "movq",
    "movmskps", "movmskpd", "pmovmskb", "andnps", "andnpd", "pandn", "shufps", "shufpd", "pshufd", "pshuflw",
    "pshufhw", "pslldq", "psrldq", "pextrw", "pinsrw", "pmulhw", "pmuludq",
    "comiss", "ucomiss", "comisd", "ucomisd", "stmxcsr", "ldmxcsr",
    "cvtsi2ss", "cvtsi2sd", "cvttss2si", "cvttsd2si", "cvtss2si", "cvtsd2si", "cvtss2sd", "cvtsd2ss",
    "cvtps2pd", "cvtpd2ps", "cvtdq2ps", "cvtdq2pd", "cvttps2dq", "cvtps2dq", "cvttpd2dq", "cvtpd2dq",
    "rcpps", "rcpss", "rsqrtps", "rsqrtss",
];

struct Tab {
    names: Vec<String>,
    sse: Vec<bool>,
}

fn tab() -> &'static Tab {
    static T: OnceLock<Tab> = OnceLock::new();
    T.get_or_init(|| {
        let mut names = vec![];
        let mut sse = vec![];
        for m in M::values() {
            let n = format!("{:?}", m).to_lowercase();
            let mut s = MOV128.contains(&n.as_str())
                || IOPS.iter().any(|x| x.0 == n)
                || SHIFT.iter().any(|x| x.0 == n)
                || UNPCK.iter().any(|x| x.0 == n)
                || OTHER.contains(&n.as_str());
            for r in ["add", "sub", "mul", "div", "min", "max", "sqrt"] {
                for suf in ["ps", "pd", "ss", "sd"] {
                    if n == format!("{}{}", r, suf) {
                        s = true;
                    }
                }
            }
            names.push(n);
            sse.push(s);
        }
        Tab { names, sse }
    })
}

/// the capstone-style mnemonic of an SSE instruction (cmp pseudo-ops spelled out)
pub fn sse_name(i: &Ins) -> String {
    if i.cmp_pred != 255 {
        let suf = match i.mn {
            M::Cmpps => "ps",
            M::Cmppd => "pd",
            M::Cmpss => "ss",
            _ => "sd",
        };
        return format!("cmp{}{}", CMPP[i.cmp_pred as usize], suf);
    }
    tab().names[i.mn as usize].clone()
}

pub fn is_sse(i: &Ins) -> bool {
    if i.cmp_pred != 255 {
        return true;
    }
    if i.mn == M::Movsd && i.is_string() {
        return true; // python: string "movsd" is in OPS too (callers test the string opcode first); "cmpsd" is not
    }
    if i.mn == M::Cmpsd {
        return false; // capstone spells the SSE form as a cmp pseudo-op; plain "cmpsd" is not in OPS
    }
    tab().sse[i.mn as usize]
}

pub fn check(i: &Ins) -> R<()> {
    for o in &i.ops {
        if o.t == OT::Reg && (32..48).contains(&o.reg) {
            return bad(format!("{}:mmx", i.name()));
        }
    }
    Ok(())
}

fn xreg(o: &Op) -> Option<u32> {
    if o.t == OT::Reg && (24..32).contains(&o.reg) {
        Some((o.reg - 24) as u32)
    } else {
        None
    }
}

const FLAGS_M: [&str; 4] = ["comiss", "ucomiss", "comisd", "ucomisd"];

fn fops(root: &str) -> Option<(u32, u32)> {
    Some(match root {
        "add" => (0xe4, 0xf0),
        "sub" => (0xe5, 0xf1),
        "mul" => (0xe6, 0xf2),
        "div" => (0xe7, 0xf3),
        _ => return None,
    })
}
fn fcmp(p: &str) -> (u32, u32) {
    match p {
        "eq" => (0x41, 0x47),
        "neq" => (0x42, 0x48),
        "lt" => (0x43, 0x49),
        _ => (0x45, 0x4b),
    }
}
fn sc(root: &str) -> Option<(u8, u8)> {
    Some(match root {
        "add" => (0x92, 0xa0),
        "sub" => (0x93, 0xa1),
        "mul" => (0x94, 0xa2),
        "div" => (0x95, 0xa3),
        "sqrt" => (0x91, 0x9f),
        _ => return None,
    })
}
const F32_EQ: u8 = 0x5b;
const F32_NE: u8 = 0x5c;
const F32_LT: u8 = 0x5d;
const F32_GT: u8 = 0x5e;
const F32_LE: u8 = 0x5f;

// SIMD opcodes
const S_LOAD: u32 = 0x00;
const S_LOAD32_SPLAT: u32 = 0x09;
const S_STORE: u32 = 0x0b;
const S_CONST: u32 = 0x0c;
const S_SHUFFLE: u32 = 0x0d;
const S_I32SPLAT: u32 = 0x11;
const S_I16X8_EXTRACT_U: u32 = 0x19;
const S_I16X8_REPLACE: u32 = 0x1a;
const S_I32X4_EXTRACT: u32 = 0x1b;
const S_I32X4_REPLACE: u32 = 0x1c;
const S_I64X2_EXTRACT: u32 = 0x1d;
const S_I64X2_REPLACE: u32 = 0x1e;
const S_F32X4_EXTRACT: u32 = 0x1f;
const S_F32X4_REPLACE: u32 = 0x20;
const S_F64X2_EXTRACT: u32 = 0x21;
const S_F64X2_REPLACE: u32 = 0x22;
const S_NOT: u32 = 0x4d;
const S_AND: u32 = 0x4e;
const S_ANDNOT: u32 = 0x4f;
const S_OR: u32 = 0x50;
const S_BITSELECT: u32 = 0x52;
const S_ANY_TRUE: u32 = 0x53;
const S_I32X4_ALL_TRUE: u32 = 0xa3;
const S_LOAD32_ZERO: u32 = 0x5c;
const S_LOAD64_ZERO: u32 = 0x5d;
const S_LOAD64_LANE: u32 = 0x57;
const S_I8X16_BITMASK: u32 = 0x64;
const S_I32X4_BITMASK: u32 = 0xa4;
const S_I64X2_BITMASK: u32 = 0xc4;
const S_I32X4_TRUNC_SAT_F32X4_S: u32 = 0xf8;
const S_F32X4_CONVERT_I32X4_S: u32 = 0xfa;
const S_F64X2_CONVERT_LOW_I32X4_S: u32 = 0xfe;
const S_I64X2_EXTMUL_LOW_I32X4_U: u32 = 0xde;
const S_I32X4_EXTMUL_LOW_I16X8_S: u32 = 0xbc;
const S_I32X4_EXTMUL_HIGH_I16X8_S: u32 = 0xbd;

impl FnCompiler {
    fn v(&mut self, op: u32, imm: &[u8]) {
        self.c.op(0xfd);
        self.c.uleb(op as u64);
        self.c.ops(imm);
    }
    fn vmem(&mut self, op: u32, off: Option<u32>, lane: Option<u8>) {
        self.c.op(0xfd);
        self.c.uleb(op as u64);
        let o = off.unwrap_or(self.c.g);
        self.c.op(0);
        self.c.uleb(o as u64);
        if let Some(l) = lane {
            self.c.op(l);
        }
    }
    fn vconst(&mut self, bs: &[u8]) {
        self.v(S_CONST, &[]);
        self.c.ops(bs);
    }
    fn shuf(&mut self, lanes: &[u8]) {
        self.v(S_SHUFFLE, &[]);
        self.c.ops(lanes);
    }

    /// Classify an SSE instruction's XMM register effects: (read_before_write, full_128bit_kill, written).
    pub(crate) fn xmm_inst_rkw(i: &Ins) -> (u8, u8, u8) {
        let m = sse_name(i);
        let rs: Vec<Option<u32>> = i.ops.iter().map(xreg).collect();
        let bit = |o: Option<&Option<u32>>| -> u8 { o.and_then(|x| *x).map_or(0, |r| 1u8 << r) };
        let r0_opt = rs.first().copied().flatten();
        let all_rd: u8 = rs.iter().flatten().fold(0u8, |a, &r| a | (1u8 << r));
        let fl = FLAGS_M.contains(&m.as_str());
        if let Some(r0) = r0_opt {
            if fl {
                return (all_rd, 0, 0);
            }
            let b0 = 1u8 << r0;
            let s1 = bit(rs.get(1));
            let ms = m.as_str();
            // Full 128-bit pure overwrites (do not read prior bits of dst r0)
            if MOV128.contains(&ms)
                || ms == "movq"
                || matches!(
                    ms,
                    "cvtps2pd"
                        | "cvtpd2ps"
                        | "cvtdq2ps"
                        | "cvtdq2pd"
                        | "cvttps2dq"
                        | "cvtps2dq"
                        | "cvttpd2dq"
                        | "cvtpd2dq"
                        | "sqrtps"
                        | "sqrtpd"
                        | "rcpps"
                        | "rsqrtps"
                        | "pshufd"
                        | "pshuflw"
                        | "pshufhw"
                )
            {
                return (s1, b0 & !s1, b0);
            }
            if ms == "movd" {
                return (0, b0, b0);
            }
            if (ms == "movss" || ms == "movsd") && i.ops.get(1).map_or(false, |o| o.t == OT::Mem) {
                // x86 movss/movsd xmm, m32/m64 zeroes upper 96/64 bits: full 128-bit kill
                return (0, b0, b0);
            }
            if matches!(ms, "xorps" | "xorpd" | "pxor" | "pcmpeqb" | "pcmpeqw" | "pcmpeqd")
                && rs.get(1) == Some(&Some(r0))
            {
                // Zero/all-ones idiom: independent of prior register contents
                return (0, b0, b0);
            }
            return (all_rd, 0, b0);
        }
        (all_rd, 0, 0)
    }

    pub fn xmm_sets(&mut self, cx: &Cx) {
        let mut rd: std::collections::BTreeSet<u8> = Default::default();
        let mut wr: std::collections::BTreeSet<u8> = Default::default();
        let mut has = false;
        for &n in &self.rpo_list {
            for i in &self.nodes[n].insns {
                if is_sse(i) {
                    has = true;
                    let (r_m, k_m, w_m) = Self::xmm_inst_rkw(i);
                    let touched = r_m | k_m | w_m;
                    for r in 0..8u8 {
                        if touched & (1 << r) != 0 {
                            rd.insert(r);
                        }
                        if w_m & (1 << r) != 0 {
                            wr.insert(r);
                        }
                    }
                } else if i.mn == M::Call {
                    if let Some(op) = i.ops.first() {
                        if op.t == OT::Imm {
                            let t = op.imm as u32;
                            if let Some(sn) = cx.m.snippets.get(&t) {
                                if sn.xmm_rd != 0 || sn.xmm_wr != 0 {
                                    has = true;
                                    for r in 0..8u8 {
                                        if (sn.xmm_rd | sn.xmm_wr) & (1 << r) != 0 {
                                            rd.insert(r);
                                        }
                                        if sn.xmm_wr & (1 << r) != 0 {
                                            wr.insert(r);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        self.xu = rd.into_iter().collect();
        self.xw = wr.into_iter().collect();
        self.has_sse = has;
        self.xmm_entry_load = 0;
        self.xmm_dirty_at_call.clear();
        self.xmm_live_after_call.clear();
        self.xmm_dirty_at_ret.clear();
        self.xmm_scalar_f32 = 0;
        self.xmm_scalar_guard = 0;
        self.xmm_dirty_marked = 0;
        if !has {
            return;
        }
        // Dataflow analysis for exact per-point XMM loads and flushes:
        // 1. Forward may_dirty (union) + must_def (intersection) from entry and after every non-no_sse call.
        // 2. At every flush point (call/tail/ijmp/ret), partial = may_dirty & !must_def must already hold
        //    valid Ctx.xmm values on paths that didn't write them -> treated as live reads in pass 3.
        // 3. Backward live-in / live-after-call across CFG -> xmm_entry_load = live_in[entry].
        let nn = self.nodes.len();
        let entry = self.rpo_list[0];
        let mut may_in = vec![0u8; nn];
        let mut may_out = vec![0u8; nn];
        let mut must_in = vec![0xffu8; nn];
        let mut must_out = vec![0xffu8; nn];
        let mut has_pred = vec![false; nn];
        for &n in &self.rpo_list {
            for &s in &self.nodes[n].succ {
                has_pred[s] = true;
            }
        }
        let classify_call = |i: &Ins| -> (bool, bool, u8, u8) {
            // returns (is_inlined_snip, is_sync_call, snip_rd, snip_wr)
            let tgt = i.ops.first().and_then(|o| (o.t == OT::Imm).then_some(o.imm as u32));
            if let Some(t) = tgt {
                if let Some(sn) = cx.m.snippets.get(&t) {
                    return (true, false, sn.xmm_rd, sn.xmm_wr);
                }
                if cx.m.no_sse.contains(&t) && cx.m.index.contains_key(&t) {
                    return (false, false, 0, 0);
                }
                if cx.m.math_intr.contains_key(&t) && !cx.m.observe {
                    // MathIntr fast path does not touch XMM; cold else calls callee, so keep dirty live!
                    return (false, false, 0, 0);
                }
            }
            (false, true, 0, 0)
        };
        // Forward fixed point
        let mut changed = true;
        while changed {
            changed = false;
            for &n in &self.rpo_list {
                let (mi, mui) = if n == entry {
                    (0u8, 0u8)
                } else if !has_pred[n] {
                    (0u8, 0u8)
                } else {
                    (may_in[n], must_in[n])
                };
                let mut md = mi;
                let mut msd = mui;
                for i in &self.nodes[n].insns {
                    if is_sse(i) {
                        let (_, _, w_m) = Self::xmm_inst_rkw(i);
                        md |= w_m;
                        msd |= w_m;
                    } else if i.mn == M::Call {
                        let (is_snip, is_sync, _srd, swr) = classify_call(i);
                        if is_snip {
                            md |= swr;
                            msd |= swr;
                        } else if is_sync {
                            md = 0;
                            msd = 0;
                        }
                    }
                }
                if md != may_out[n] || msd != must_out[n] {
                    may_out[n] = md;
                    must_out[n] = msd;
                    changed = true;
                }
            }
            if changed {
                may_in.fill(0);
                must_in.fill(0xff);
                for &n in &self.rpo_list {
                    for &s in &self.nodes[n].succ {
                        may_in[s] |= may_out[n];
                        must_in[s] &= must_out[n];
                    }
                }
            }
        }
        // Record per-point dirty masks and partial-flush read requirements
        let mut flush_partial: rustc_hash::FxHashMap<u32, u8> = Default::default();
        let mut exit_partial = vec![0u8; nn];
        for &n in &self.rpo_list {
            let mut md = if n == entry || !has_pred[n] { 0u8 } else { may_in[n] };
            let mut msd = if n == entry || !has_pred[n] { 0u8 } else { must_in[n] };
            for i in &self.nodes[n].insns {
                if is_sse(i) {
                    let (_, _, w_m) = Self::xmm_inst_rkw(i);
                    md |= w_m;
                    msd |= w_m;
                } else if i.mn == M::Call {
                    let (is_snip, is_sync, _srd, swr) = classify_call(i);
                    if is_snip {
                        md |= swr;
                        msd |= swr;
                        self.xmm_dirty_at_call.insert(i.address, md);
                        let part = md & !msd;
                        if part != 0 {
                            flush_partial.insert(i.address, part);
                        }
                    } else if is_sync {
                        self.xmm_dirty_at_call.insert(i.address, md);
                        let part = md & !msd;
                        if part != 0 {
                            flush_partial.insert(i.address, part);
                        }
                        md = 0;
                        msd = 0;
                    } else {
                        self.xmm_dirty_at_call.insert(i.address, md);
                        let part = md & !msd;
                        if part != 0 {
                            flush_partial.insert(i.address, part);
                        }
                    }
                }
            }
            let nd = &self.nodes[n];
            if matches!(nd.term, NT::Ret | NT::Tail(_) | NT::Ijmp | NT::DSwitch(_)) {
                if let Some(last) = nd.insns.last() {
                    if matches!(nd.term, NT::Ret) {
                        let lo = cx.m.xmm_live_out.get(&self.entry).copied().unwrap_or(0xff);
                        let fm = md & lo;
                        self.xmm_dirty_at_ret.insert(last.address, fm);
                        exit_partial[n] = fm & !msd;
                    } else {
                        self.xmm_dirty_at_call.insert(last.address, md);
                        exit_partial[n] = md & !msd;
                    }
                }
            }
        }
        // Backward fixed point for live XMM registers
        let mut live_in = vec![0u8; nn];
        let mut live_out = vec![0u8; nn];
        let mut changed = true;
        while changed {
            changed = false;
            for &n in self.rpo_list.iter().rev() {
                let mut lo = exit_partial[n];
                for &s in &self.nodes[n].succ {
                    lo |= live_in[s];
                }
                live_out[n] = lo;
                let mut lv = lo;
                for i in self.nodes[n].insns.iter().rev() {
                    if is_sse(i) {
                        let (r_m, k_m, _w_m) = Self::xmm_inst_rkw(i);
                        lv = (lv & !k_m) | r_m;
                    } else if i.mn == M::Call {
                        let (is_snip, is_sync, srd, _swr) = classify_call(i);
                        let fp = flush_partial.get(&i.address).copied().unwrap_or(0);
                        if is_snip {
                            lv |= srd | fp;
                        } else if is_sync {
                            self.xmm_live_after_call.insert(i.address, lv);
                            lv = fp;
                        } else {
                            // no_sse or MathIntr: on MathIntr cold else, reload lv | dirty
                            let d = self.xmm_dirty_at_call.get(&i.address).copied().unwrap_or(0);
                            self.xmm_live_after_call.insert(i.address, lv | d);
                            lv |= fp;
                        }
                    }
                }
                if lv != live_in[n] {
                    live_in[n] = lv;
                    changed = true;
                }
            }
        }
        self.xmm_entry_load = live_in[entry];
        // Scalar-f32 XMM register promotion: promote XMM regs that only participate in scalar-f32 ops
        // (and register-to-register movaps/movups or self-zero xorps) from v128 (L_X+r) to f32 (L_XF+r).
        // Eliminates f32x4.extract_lane 0 / f32x4.replace_lane 0 (ARM64 NEON INS partial-reg RMW stalls).
        if cx.m.superopt && !cx.m.observe && !self.in_snippet {
            let mut cand: u8 = self.xu.iter().fold(0u8, |a, &r| a | (1u8 << r));
            let mut benefit: u8 = 0; // regs that save extract/replace/shuffle (ALU, cmp, cvt, reg-reg movss, or xorps/andps/orps)
            let mut mov_edges: Vec<(u8, u8)> = Vec::new();
            for &n in &self.rpo_list {
                for i in &self.nodes[n].insns {
                    if i.mn == M::Call {
                        let (is_snip, _, srd, swr) = classify_call(i);
                        if is_snip {
                            cand &= !(srd | swr);
                        }
                    } else if is_sse(i) {
                        let m = sse_name(i);
                        let m = m.as_str();
                        let dr = i.ops.first().and_then(xreg);
                        let sr = i.ops.get(1).and_then(xreg);
                        let (r_m, k_m, w_m) = Self::xmm_inst_rkw(i);
                        let touched = r_m | k_m | w_m;
                        match m {
                            "movss" => {
                                if dr.is_some() && sr.is_some() {
                                    benefit |= touched;
                                }
                            }
                            "addss" | "subss" | "mulss" | "divss" | "minss" | "maxss" | "sqrtss" | "rcpss"
                            | "rsqrtss" | "comiss" | "ucomiss" | "cvtsi2ss" | "cvttss2si" | "cvtss2si" => {
                                benefit |= touched;
                            }
                            "cvtss2sd" => {
                                if let Some(s) = sr {
                                    benefit |= 1u8 << s;
                                }
                                if let Some(d) = dr {
                                    cand &= !(1u8 << d);
                                }
                            }
                            "cvtsd2ss" => {
                                if let Some(d) = dr {
                                    benefit |= 1u8 << d;
                                }
                                if let Some(s) = sr {
                                    cand &= !(1u8 << s);
                                }
                            }
                            "xorps" | "xorpd" | "pxor" if dr.is_some() && dr == sr => {}
                            "xorps" | "andps" | "orps" if dr.is_some() && sr.is_none() => {
                                benefit |= touched;
                            }
                            "movaps" | "movups" if dr.is_some() && sr.is_some() => {
                                mov_edges.push((dr.unwrap() as u8, sr.unwrap() as u8));
                            }
                            _ => cand &= !touched,
                        }
                    }
                }
            }
            if cand != 0 {
                // Propagate `benefit` across movaps/movups reg,reg copies so an equivalence class promotes together.
                loop {
                    let mut changed = false;
                    for &(d, s) in &mov_edges {
                        let b = ((benefit >> d) | (benefit >> s)) & 1;
                        if b != 0 {
                            let mask = (1u8 << d) | (1u8 << s);
                            if (benefit & mask) != mask {
                                benefit |= mask;
                                changed = true;
                            }
                        }
                    }
                    if !changed {
                        break;
                    }
                }
                let mut flushed: u8 = 0;
                for &m in self.xmm_dirty_at_call.values() {
                    flushed |= m;
                }
                for &m in self.xmm_dirty_at_ret.values() {
                    flushed |= m;
                }
                // Profitability filter: don't pay a 22-byte v128.const+replace_lane flush for pure movss copy stubs
                // (e.g. `movss xmm0, [eax]; movss [ecx], xmm0; ret`) that have zero scalar ALU/cmp/cvt ops.
                cand &= !flushed | benefit;
                let mut guard_need: u8 = 0;
                if cand & flushed != 0 {
                    // Forward must-dataflow for upper 96 bits:
                    //   uz_strict[r] = 1 iff upper 96 bits are guaranteed 0 on ALL paths.
                    //   uz_clean[r]  = 1 iff on EVERY path either r was NEVER written since entry/sync-call,
                    //                    OR upper 96 bits are guaranteed 0!
                    // At a flush point:
                    //   - !uz_clean[r] => drop r (could be dirty with unknown upper 96 bits).
                    //   - uz_clean[r] && uz_strict[r] => unconditional [L_XF+r, 0, 0, 0] flush.
                    //   - uz_clean[r] && !uz_strict[r] => conditional flush guarded by runtime L_XDIRTY bit!
                    let mut uzs_in = vec![0xffu8; nn];
                    let mut uzs_out = vec![0xffu8; nn];
                    let mut uzc_in = vec![0xffu8; nn];
                    let mut uzc_out = vec![0xffu8; nn];
                    let step_uz = |uzs: &mut u8, uzc: &mut u8, i: &Ins| {
                        if is_sse(i) {
                            let m = sse_name(i);
                            let m = m.as_str();
                            let dr = i.ops.first().and_then(xreg);
                            let sr = i.ops.get(1).and_then(xreg);
                            let (_, _, w_m) = Self::xmm_inst_rkw(i);
                            if m == "movss" && dr.is_some() && sr.is_none() {
                                let bit = 1u8 << dr.unwrap();
                                *uzs |= bit;
                                *uzc |= bit;
                            } else if matches!(m, "xorps" | "xorpd" | "pxor") && dr.is_some() && dr == sr {
                                let bit = 1u8 << dr.unwrap();
                                *uzs |= bit;
                                *uzc |= bit;
                            } else if matches!(m, "movaps" | "movups") && dr.is_some() && sr.is_some() {
                                let (d, s) = (dr.unwrap(), sr.unwrap());
                                let s_zero = (*uzs & (1u8 << s)) != 0;
                                if s_zero {
                                    *uzs |= 1u8 << d;
                                    *uzc |= 1u8 << d;
                                } else {
                                    *uzs &= !(1u8 << d);
                                    *uzc &= !(1u8 << d);
                                }
                            } else if matches!(
                                m,
                                "movss" | "addss" | "subss" | "mulss" | "divss" | "minss" | "maxss" | "sqrtss" | "rcpss"
                                    | "rsqrtss" | "cvtsi2ss" | "cvtsd2ss"
                            ) {
                                // Scalar writes modify lane 0 and preserve upper 96 bits of dst:
                                // if dst wasn't already strictly zero-upper, dst is now dirty with unknown upper bits!
                                if let Some(d) = dr {
                                    let bit = 1u8 << d;
                                    if (*uzs & bit) == 0 {
                                        *uzc &= !bit;
                                    }
                                }
                            } else {
                                *uzs &= !w_m;
                                *uzc &= !w_m;
                            }
                        } else if i.mn == M::Call {
                            let (is_snip, is_sync, _, swr) = classify_call(i);
                            if is_snip {
                                *uzs &= !swr;
                                *uzc &= !swr;
                            } else if is_sync {
                                // After a sync call, dirty resets to 0 (nothing written yet since call).
                                *uzs = 0;
                                *uzc = 0xff;
                            } else {
                                // no_sse preserves XMM; MathIntr cold else reloads unknown upper bits while keeping dirty.
                                let is_no_sse = i
                                    .ops
                                    .first()
                                    .and_then(|o| (o.t == OT::Imm).then_some(o.imm as u32))
                                    .is_some_and(|t| cx.m.no_sse.contains(&t) && cx.m.index.contains_key(&t));
                                if !is_no_sse {
                                    *uzs = 0;
                                    *uzc = 0;
                                }
                            }
                        }
                    };
                    let mut changed = true;
                    while changed {
                        changed = false;
                        for &n in &self.rpo_list {
                            let (mut uzs, mut uzc) = if n == entry || !has_pred[n] {
                                (0u8, 0xffu8)
                            } else {
                                (uzs_in[n], uzc_in[n])
                            };
                            for i in &self.nodes[n].insns {
                                step_uz(&mut uzs, &mut uzc, i);
                            }
                            if uzs != uzs_out[n] || uzc != uzc_out[n] {
                                uzs_out[n] = uzs;
                                uzc_out[n] = uzc;
                                changed = true;
                            }
                        }
                        if changed {
                            uzs_in.fill(0xff);
                            uzc_in.fill(0xff);
                            for &n in &self.rpo_list {
                                for &s in &self.nodes[n].succ {
                                    uzs_in[s] &= uzs_out[n];
                                    uzc_in[s] &= uzc_out[n];
                                }
                            }
                        }
                    }
                    for &n in &self.rpo_list {
                        let (mut uzs, mut uzc) = if n == entry || !has_pred[n] {
                            (0u8, 0xffu8)
                        } else {
                            (uzs_in[n], uzc_in[n])
                        };
                        for i in &self.nodes[n].insns {
                            if i.mn == M::Call {
                                if let Some(&fm) = self.xmm_dirty_at_call.get(&i.address) {
                                    cand &= !(fm & !uzc);
                                    guard_need |= fm & uzc & !uzs;
                                }
                            }
                            step_uz(&mut uzs, &mut uzc, i);
                        }
                        let nd = &self.nodes[n];
                        if matches!(nd.term, NT::Ret | NT::Tail(_) | NT::Ijmp | NT::DSwitch(_)) {
                            if let Some(last) = nd.insns.last() {
                                let fm = if matches!(nd.term, NT::Ret) {
                                    self.xmm_dirty_at_ret.get(&last.address).copied().unwrap_or(0)
                                } else {
                                    self.xmm_dirty_at_call.get(&last.address).copied().unwrap_or(0)
                                };
                                cand &= !(fm & !uzc);
                                guard_need |= fm & uzc & !uzs;
                            }
                        }
                    }
                }
                // Fixed-point closure across movaps/movups reg,reg copies: both sides share representation.
                loop {
                    let mut changed = false;
                    for &(d, s) in &mov_edges {
                        let dc = (cand >> d) & 1;
                        let sc = (cand >> s) & 1;
                        if dc != sc {
                            cand &= !((1u8 << d) | (1u8 << s));
                            changed = true;
                        }
                    }
                    if !changed {
                        break;
                    }
                }
                self.xmm_scalar_f32 = cand;
                self.xmm_scalar_guard = cand & guard_need;
            }
        }
    }

    #[inline]
    pub fn is_scalar_f32(&self, r: u32) -> bool {
        (self.xmm_scalar_f32 & (1u8 << r)) != 0
    }

    #[inline]
    fn set_xf(&mut self, dr: u32) {
        self.c.set(L_XF + dr);
        let bit = 1u8 << dr;
        if (self.xmm_scalar_guard & bit) != 0 && (self.xmm_dirty_marked & bit) == 0 {
            self.xmm_dirty_marked |= bit;
            self.c.get(crate::x87::L_XDIRTY);
            self.c.i32(bit as i64);
            self.c.op(OR);
            self.c.set(crate::x87::L_XDIRTY);
        }
    }

    pub fn xmm_load_mask(&mut self, cx: &Cx, mask: u8) {
        if mask == 0 {
            return;
        }
        if mask.count_ones() >= 2 {
            self.c.gget(cx.m.g_xb);
            self.c.set(L_T0);
            for r in 0..8u32 {
                if mask & (1 << r) != 0 {
                    self.c.get(L_T0);
                    if self.is_scalar_f32(r) {
                        self.c.gmem_off(F32_LOAD, 16 * r);
                        self.c.set(L_XF + r);
                    } else {
                        self.vmem(S_LOAD, Some(16 * r), None);
                        self.c.set(L_X + r);
                    }
                }
            }
        } else {
            let r = mask.trailing_zeros();
            self.c.gget(cx.m.g_xb);
            if self.is_scalar_f32(r) {
                self.c.gmem_off(F32_LOAD, 16 * r);
                self.c.set(L_XF + r);
            } else {
                self.vmem(S_LOAD, Some(16 * r), None);
                self.c.set(L_X + r);
            }
        }
    }

    pub fn xmm_flush_mask(&mut self, cx: &Cx, mask: u8) {
        if mask == 0 {
            return;
        }
        let guarded = mask & self.xmm_scalar_guard;
        let unguarded = mask & !guarded;
        if unguarded != 0 {
            let n_sc = (unguarded & self.xmm_scalar_f32).count_ones();
            if unguarded.count_ones() >= 2 {
                self.c.gget(cx.m.g_xb);
                self.c.set(L_T0);
                if n_sc >= 2 {
                    self.vconst(&[0; 16]);
                    self.c.set(L_VA);
                }
                for r in 0..8u32 {
                    if unguarded & (1 << r) != 0 {
                        self.c.get(L_T0);
                        if self.is_scalar_f32(r) {
                            if n_sc >= 2 {
                                self.c.get(L_VA);
                            } else {
                                self.vconst(&[0; 16]);
                            }
                            self.c.get(L_XF + r);
                            self.v(S_F32X4_REPLACE, &[0]);
                        } else {
                            self.c.get(L_X + r);
                        }
                        self.vmem(S_STORE, Some(16 * r), None);
                    }
                }
            } else {
                let r = unguarded.trailing_zeros();
                self.c.gget(cx.m.g_xb);
                if self.is_scalar_f32(r) {
                    self.vconst(&[0; 16]);
                    self.c.get(L_XF + r);
                    self.v(S_F32X4_REPLACE, &[0]);
                } else {
                    self.c.get(L_X + r);
                }
                self.vmem(S_STORE, Some(16 * r), None);
            }
        }
        if guarded != 0 {
            if guarded.count_ones() >= 2 {
                self.c.get(crate::x87::L_XDIRTY);
                self.c.i32(guarded as i64);
                self.c.ops(&[AND, IF, 0x40]);
                self.c.gget(cx.m.g_xb);
                self.c.set(L_T0);
                self.vconst(&[0; 16]);
                self.c.set(L_VA);
                for r in 0..8u32 {
                    if guarded & (1 << r) != 0 {
                        self.c.get(crate::x87::L_XDIRTY);
                        self.c.i32(1i64 << r);
                        self.c.ops(&[AND, IF, 0x40]);
                        self.c.get(L_T0);
                        self.c.get(L_VA);
                        self.c.get(L_XF + r);
                        self.v(S_F32X4_REPLACE, &[0]);
                        self.vmem(S_STORE, Some(16 * r), None);
                        self.c.op(END);
                    }
                }
                self.c.op(END);
            } else {
                let r = guarded.trailing_zeros();
                self.c.get(crate::x87::L_XDIRTY);
                self.c.i32(1i64 << r);
                self.c.ops(&[AND, IF, 0x40]);
                self.c.gget(cx.m.g_xb);
                self.vconst(&[0; 16]);
                self.c.get(L_XF + r);
                self.v(S_F32X4_REPLACE, &[0]);
                self.vmem(S_STORE, Some(16 * r), None);
                self.c.op(END);
            }
        }
    }

    fn vsrc(&mut self, cx: &Cx, o: &Op) -> R<()> {
        if let Some(r) = xreg(o) {
            self.c.get(L_X + r);
        } else {
            let d = self.addr_fold(cx, &o.mem, true, cx.m.superopt)?;
            let off = self.c.g + d;
            self.vmem(S_LOAD, Some(off), None);
        }
        Ok(())
    }

    pub(crate) fn fsrc(&mut self, cx: &Cx, o: &Op, dbl: bool) -> R<()> {
        if let Some(r) = xreg(o) {
            if !dbl && self.is_scalar_f32(r) {
                self.c.get(L_XF + r);
            } else {
                self.c.get(L_X + r);
                self.v(if dbl { S_F64X2_EXTRACT } else { S_F32X4_EXTRACT }, &[0]);
            }
        } else {
            if self.stk_active {
                if dbl && self.stk_try_rd_f64(&o.mem) {
                    return Ok(());
                }
                if !dbl && self.stk_try_rd_f32(&o.mem) {
                    return Ok(());
                }
            }
            let d = self.addr_fold(cx, &o.mem, true, cx.m.superopt)?;
            let off = self.c.g + d;
            self.c.gmem_off(if dbl { 0x2b } else { 0x2a }, off);
            self.stk_record_load_miss(&o.mem, if dbl { StkKind::F64 } else { StkKind::F32 }, if dbl { 8 } else { 4 }, cx.m.fast_nan);
        }
        Ok(())
    }

    pub(crate) fn emit_load32_splat(&mut self, cx: &Cx, dr: u32, mem: &MemOp) -> R<()> {
        let d = self.addr_fold(cx, mem, true, true)?;
        let off = self.c.g + d;
        self.vmem(S_LOAD32_SPLAT, Some(off), None);
        self.c.set(L_X + dr);
        Ok(())
    }

    fn fix_scalar(&mut self, cx: &Cx, dbl: bool) {
        if cx.m.fast_nan && !crate::fc::nan_trace() {
            return;
        }
        let (a, b, r) = if dbl { (L_FT0, L_FT1, L_DR) } else { (L_SA, L_SB, L_SR) };
        let va = self.cur;
        let c = &mut self.c;
        c.tee(r);
        c.get(r);
        c.op(if dbl { F64_NE } else { F32_NE });
        if cx.m.superopt {
            c.hint(0);
        }
        c.ops(&[0x04, 0x40]);
        if crate::fc::nan_trace() {
            c.i32(0);
            c.i32(va as i64);
            c.store(32, Some(0x1000));
        }
        for x in [a, b] {
            c.get(x);
            c.op(if dbl { 0xbd } else { 0xbc });
        }
        c.call(if dbl { cx.m.f_nan64 } else { cx.m.f_nan32 }, false);
        c.op(if dbl { 0xbf } else { 0xbe });
        c.set(r);
        c.op(0x0b);
        c.get(r);
    }

    /// One NaN check for a straight-line run of packed SSE (FMOD's mixer
    /// loop body: 16 arithmetic ops, 8 stores, one check per iteration).
    /// add/sub/mul/div turn any NaN input into a NaN output, so a value
    /// is checked once, when it is overwritten by a non-arithmetic op or
    /// at the end. The run keeps every vector it read; if any lane came
    /// out NaN it restores the registers and replays itself exactly from
    /// those reads, rewriting its stores. A replay must never read the
    /// run's own writes: a read that overlaps an earlier store through the
    /// same registers ends the run, and reads through other registers are
    /// guarded at run time (see `windows`).
    pub fn packed_run(&mut self, cx: &mut Cx, insns: &[std::rc::Rc<Ins>]) -> R<usize> {
        #[derive(Clone, Copy)]
        enum K {
            Arith(u32, u32, u32), // dst, src local, op
            Load(u32, u32, usize), // dst, slot, instructions
            Other,                 // reads registers only: copies, shuffles, stores
        }
        // Accesses through the same registers overlap by displacement alone.
        // Others (FMOD reads samples via esi, mixes into edi) get one
        // runtime test of their windows; if they may meet, the run takes
        // the plain per-op path instead.
        let key = |m: &MemOp| (m.base, m.index, if m.index == RNONE { 0 } else { m.scale }, m.seg);
        let mut run: Vec<(usize, K)> = vec![];
        let mut stores: Vec<(MemOp, u64)> = vec![];
        // (read key, store key) -> (read window, store window) as [lo, hi) displacements
        let mut windows: Vec<((MemOp, MemOp), (i64, i64), (i64, i64))> = vec![];
        let mut writes = 0u8;
        let (mut slots, mut ariths, mut k) = (0u32, 0, 0);
        while k < insns.len() {
            let i = &insns[k];
            let n = sse_name(i);
            let (d, s) = (i.ops.first().and_then(xreg), i.ops.get(1));
            if d.is_some_and(|r| self.is_scalar_f32(r)) || s.and_then(xreg).is_some_and(|r| self.is_scalar_f32(r)) {
                break;
            }
            let rd = |o: &Op| o.t == OT::Mem && (o.size == 16 || o.size == 4);
            let read = s.filter(|o| o.t == OT::Mem);
            let mut next = windows.clone();
            if let Some(m) = read {
                if slots == N_MEM {
                    break;
                }
                let n = m.size as i64;
                let mut ok = true;
                for (w, wn) in &stores {
                    let wn = *wn as i64;
                    if key(&m.mem) == key(w) {
                        ok &= m.mem.disp + n <= w.disp || w.disp + wn <= m.mem.disp;
                    } else if let Some(g) = next.iter_mut().find(|g| key(&g.0 .0) == key(&m.mem) && key(&g.0 .1) == key(w)) {
                        g.1 = (g.1 .0.min(m.mem.disp), g.1 .1.max(m.mem.disp + n));
                        g.2 = (g.2 .0.min(w.disp), g.2 .1.max(w.disp + wn));
                    } else {
                        next.push(((m.mem, *w), (m.mem.disp, m.mem.disp + n), (w.disp, w.disp + wn)));
                    }
                }
                if !ok || next.len() > 2 || next.iter().any(|g| g.1 .1 - g.1 .0 > 0x10000 || g.2 .1 - g.2 .0 > 0x10000) {
                    break;
                }
            }
            let op = match i.mn {
                M::Addps => Some(0xe4),
                M::Subps => Some(0xe5),
                M::Mulps => Some(0xe6),
                M::Divps => Some(0xe7),
                _ => None,
            };
            let kind = match (op, d, s) {
                (Some(op), Some(d), Some(o)) if xreg(o).is_some() => K::Arith(d, L_X + xreg(o).unwrap(), op),
                (Some(op), Some(d), Some(o)) if o.t == OT::Mem && o.size == 16 => {
                    slots += 1;
                    K::Arith(d, L_MEM + slots - 1, op)
                }
                (None, Some(d), Some(o)) if rd(o) && (MOV128.contains(&n.as_str()) || n == "movss") => {
                    let next = insns.get(k + 1);
                    let splat = n == "movss"
                        && next.is_some_and(|j| j.mn == M::Shufps && j.ops[0].t == OT::Reg && xreg(&j.ops[0]) == Some(d) && xreg(&j.ops[1]) == Some(d) && j.ops[2].imm & 255 == 0);
                    slots += 1;
                    K::Load(d, L_MEM + slots - 1, if splat && cx.m.superopt { 2 } else { 1 })
                }
                (None, Some(d), Some(o))
                    if xreg(o).is_some()
                        && (MOV128.contains(&n.as_str())
                            || matches!(
                                n.as_str(),
                                "andps" | "andnps" | "orps" | "xorps"
                                    | "pand" | "pandn" | "por" | "pxor"
                                    | "unpcklps" | "unpckhps" | "movlhps" | "movhlps"
                                    | "pshufd"
                            )
                            || (n == "shufps" && i.ops.len() == 3)) =>
                {
                    writes |= 1 << d;
                    K::Other
                }
                (None, None, Some(o)) if i.ops[0].t == OT::Mem && xreg(o).is_some() && (MOV128.contains(&n.as_str()) || n == "movss") => {
                    stores.push((i.ops[0].mem, i.ops[0].size as u64));
                    K::Other
                }
                _ => break,
            };
            match kind {
                K::Arith(d, _, _) => {
                    ariths += 1;
                    writes |= 1 << d;
                }
                K::Load(d, _, _) => writes |= 1 << d,
                K::Other => {}
            }
            windows = next;
            run.push((k, kind));
            k += if let K::Load(_, _, n) = kind { n } else { 1 };
        }
        while matches!(run.last(), Some((_, K::Other | K::Load(..)))) {
            run.pop();
        }
        if ariths < 2 {
            // A lone op keeps its inline check.
            return Ok(0);
        }
        let len = match run.last() {
            Some(&(k, K::Load(_, _, n))) => k + n,
            Some(&(k, _)) => k + 1,
            None => return Ok(0),
        };
        for (k, &((rm, wm), (rlo, rhi), (wlo, whi))) in windows.iter().enumerate() {
            // [a, a+n) and [b, b+m) are disjoint iff b-a >= n and a-b >= m, unsigned.
            for (m, lo, t) in [(rm, rlo, L_T1), (wm, wlo, L_T2)] {
                self.addr(cx, &MemOp { disp: lo, ..m }, true)?;
                self.c.set(t);
            }
            for (j, (x, y, n)) in [(L_T2, L_T1, rhi - rlo), (L_T1, L_T2, whi - wlo)].into_iter().enumerate() {
                self.c.get(x);
                self.c.get(y);
                self.c.op(SUB);
                self.c.i32(n);
                self.c.op(GE_U);
                if j + k > 0 {
                    self.c.op(AND);
                }
            }
        }
        if !windows.is_empty() {
            self.c.hint(1);
            self.c.ops(&[IF, 0x40]);
        }
        let regs = || (0..8u32).filter(move |r| writes & (1 << r) != 0);
        for r in regs() {
            self.c.get(L_X + r);
            self.c.set(L_OLD + r);
        }
        let mut dirty = 0u8;
        let mut acc = false;
        let check = |me: &mut Self, r: u32, dirty: &mut u8, acc: &mut bool| {
            if *dirty & (1 << r) != 0 {
                if *acc {
                    me.c.get(L_VR);
                }
                me.c.get(L_X + r);
                if *acc {
                    me.v(0xe4, &[]);
                }
                me.c.set(L_VR);
                *acc = true;
                *dirty &= !(1 << r);
            }
        };
        for &(k, kind) in &run {
            let i = &insns[k];
            self.cur = i.address;
            match kind {
                K::Arith(d, s, op) => {
                    self.c.get(L_X + d);
                    if s >= L_MEM {
                        self.vsrc(cx, &i.ops[1])?;
                        self.c.tee(s);
                    } else {
                        self.c.get(s);
                    }
                    self.v(op, &[]);
                    self.c.set(L_X + d);
                    dirty |= 1 << d;
                }
                K::Load(d, slot, n) => {
                    check(self, d, &mut dirty, &mut acc);
                    if n == 2 {
                        self.emit_load32_splat(cx, d, &i.ops[1].mem)?;
                    } else {
                        self.sse_emit(cx, i)?;
                    }
                    self.c.get(L_X + d);
                    self.c.set(slot);
                }
                K::Other => {
                    if let Some(d) = i.ops.first().and_then(xreg) {
                        check(self, d, &mut dirty, &mut acc);
                    }
                    self.sse_emit(cx, i)?;
                }
            }
        }
        for r in regs() {
            check(self, r, &mut dirty, &mut acc);
        }
        // Opposite infinities also take this edge; the replay keeps ordered lanes.
        self.c.get(L_VR);
        self.c.get(L_VR);
        self.v(fcmp("eq").0, &[]);
        self.v(S_I32X4_ALL_TRUE, &[]);
        self.c.op(EQZ);
        self.c.hint(0);
        self.c.ops(&[IF, 0x40]);
        for r in regs() {
            self.c.get(L_OLD + r);
            self.c.set(L_X + r);
        }
        for &(k, kind) in &run {
            let i = &insns[k];
            self.cur = i.address;
            match kind {
                K::Arith(d, s, op) => {
                    self.c.get(L_X + d);
                    self.c.get(s);
                    self.c.get(L_X + d);
                    self.c.get(s);
                    self.v(op, &[]);
                    self.c.call(cx.m.f_fixps, false);
                    self.c.set(L_X + d);
                }
                K::Load(d, slot, _) => {
                    self.c.get(slot);
                    self.c.set(L_X + d);
                }
                K::Other => self.sse_emit(cx, i)?,
            }
        }
        self.c.op(END);
        if !windows.is_empty() {
            self.c.op(ELSE);
            for i in &insns[..len] {
                self.cur = i.address;
                self.sse_emit(cx, i)?;
            }
            self.c.op(END);
        }
        Ok(len)
    }

    fn fix_packed(&mut self, cx: &Cx, dbl: bool) {
        if cx.m.fast_nan && !crate::fc::nan_trace() {
            return;
        }
        let va = self.cur;
        self.c.tee(L_VR);
        self.c.get(L_VR);
        let n = fcmp("neq");
        self.v(if dbl { n.1 } else { n.0 }, &[]);
        self.v(S_ANY_TRUE, &[]);
        let c = &mut self.c;
        if cx.m.superopt {
            c.hint(0);
        }
        c.ops(&[0x04, 0x40]);
        if crate::fc::nan_trace() {
            c.i32(0);
            c.i32(va as i64);
            c.store(32, Some(0x1000));
        }
        c.get(L_VA);
        c.get(L_VB);
        c.get(L_VR);
        c.call(if dbl { cx.m.f_fixpd } else { cx.m.f_fixps }, false);
        c.set(L_VR);
        c.op(0x0b);
        c.get(L_VR);
    }

    pub fn sse_emit(&mut self, cx: &mut Cx, i: &Ins) -> R<()> {
        let m = sse_name(i);
        let m = m.as_str();
        let o = &i.ops;
        let d = o.first().copied();
        let dr = d.as_ref().and_then(xreg);
        if MOV128.contains(&m) {
            if let Some(dr) = dr {
                if self.is_scalar_f32(dr) {
                    let sr = xreg(&o[1]).unwrap();
                    self.c.get(L_XF + sr);
                    self.set_xf(dr);
                    return Ok(());
                }
                self.vsrc(cx, &o[1])?;
                self.c.set(L_X + dr);
            } else {
                let d_off = self.addr_fold(cx, &d.unwrap().mem, true, cx.m.superopt)?;
                let off = self.c.g + d_off;
                self.c.get(L_X + xreg(&o[1]).unwrap());
                self.vmem(S_STORE, Some(off), None);
            }
            return Ok(());
        }
        if m == "movss" || m == "movsd" {
            let w: u8 = if m == "movss" { 4 } else { 8 };
            let sr = xreg(&o[1]);
            if w == 4 {
                if let (Some(dr), Some(sr)) = (dr, sr) {
                    if self.is_scalar_f32(dr) {
                        self.fsrc(cx, &o[1], false)?;
                        self.set_xf(dr);
                        return Ok(());
                    }
                    if self.is_scalar_f32(sr) {
                        self.c.get(L_X + dr);
                        self.c.get(L_XF + sr);
                        self.v(S_F32X4_REPLACE, &[0]);
                        self.c.set(L_X + dr);
                        return Ok(());
                    }
                } else if let Some(dr) = dr {
                    if self.is_scalar_f32(dr) {
                        self.fsrc(cx, &o[1], false)?;
                        self.set_xf(dr);
                        return Ok(());
                    }
                } else if let Some(sr) = sr {
                    if self.is_scalar_f32(sr) {
                        let dm = d.unwrap().mem;
                        let d_off = self.addr_fold(cx, &dm, true, cx.m.superopt)?;
                        let off = self.c.g + d_off;
                        self.c.get(L_XF + sr);
                        self.stk_record_store(&dm, StkKind::F32, 4, cx.m.fast_nan);
                        self.c.gmem_off(F32_STORE, off);
                        return Ok(());
                    }
                }
            }
            if let (Some(dr), Some(sr)) = (dr, sr) {
                self.c.get(L_X + dr);
                self.c.get(L_X + sr);
                let lanes: Vec<u8> = (16..16 + w).chain(w..16).collect();
                self.shuf(&lanes);
                self.c.set(L_X + dr);
            } else if let Some(dr) = dr {
                let d_off = self.addr_fold(cx, &o[1].mem, true, cx.m.superopt)?;
                let off = self.c.g + d_off;
                self.vmem(if w == 4 { S_LOAD32_ZERO } else { S_LOAD64_ZERO }, Some(off), None);
                self.c.set(L_X + dr);
            } else {
                let d_off = self.addr_fold(cx, &d.unwrap().mem, true, cx.m.superopt)?;
                let off = self.c.g + d_off;
                self.c.get(L_X + sr.unwrap());
                if w == 4 {
                    self.v(S_I32X4_EXTRACT, &[0]);
                    self.stk_record_store(&d.unwrap().mem, StkKind::I32, 4, cx.m.fast_nan);
                    self.c.store(32, Some(off));
                } else {
                    self.v(S_I64X2_EXTRACT, &[0]);
                    self.c.gmem_off(0x37, off);
                }
            }
            return Ok(());
        }
        if matches!(m, "movlps" | "movlpd" | "movhps" | "movhpd") {
            let lane = if m.as_bytes()[3] == b'h' { 1 } else { 0 };
            if let Some(dr) = dr {
                let d_off = self.addr_fold(cx, &o[1].mem, true, cx.m.superopt)?;
                let off = self.c.g + d_off;
                self.c.get(L_X + dr);
                self.vmem(S_LOAD64_LANE, Some(off), Some(lane));
                self.c.set(L_X + dr);
            } else {
                let d_off = self.addr_fold(cx, &d.unwrap().mem, true, cx.m.superopt)?;
                let off = self.c.g + d_off;
                self.c.get(L_X + xreg(&o[1]).unwrap());
                self.v(S_I64X2_EXTRACT, &[lane]);
                self.c.gmem_off(0x37, off);
            }
            return Ok(());
        }
        if m == "movhlps" || m == "movlhps" {
            let dr = dr.unwrap();
            self.c.get(L_X + dr);
            self.c.get(L_X + xreg(&o[1]).unwrap());
            let lanes: Vec<u8> = if m == "movhlps" { (24..32).chain(8..16).collect() } else { (0..8).chain(16..24).collect() };
            self.shuf(&lanes);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if m == "movd" || m == "movq" {
            let sr = xreg(&o[1]);
            if let Some(dr) = dr {
                if let Some(sr) = sr {
                    self.vconst(&[0; 16]);
                    self.c.get(L_X + sr);
                    self.v(S_I64X2_EXTRACT, &[0]);
                    self.v(S_I64X2_REPLACE, &[0]);
                } else if o[1].t == OT::Mem {
                    let d_off = self.addr_fold(cx, &o[1].mem, true, cx.m.superopt)?;
                    let off = self.c.g + d_off;
                    self.vmem(if m == "movd" { S_LOAD32_ZERO } else { S_LOAD64_ZERO }, Some(off), None);
                } else {
                    self.vconst(&[0; 16]);
                    self.rd(cx, &o[1], Some(32))?;
                    self.v(S_I32X4_REPLACE, &[0]);
                }
                self.c.set(L_X + dr);
                return Ok(());
            }
            let sr = sr.unwrap();
            if m == "movq" {
                let d_off = self.addr_fold(cx, &d.unwrap().mem, true, cx.m.superopt)?;
                let off = self.c.g + d_off;
                self.c.get(L_X + sr);
                self.v(S_I64X2_EXTRACT, &[0]);
                self.c.gmem_off(0x37, off);
                return Ok(());
            }
            return self.wr(cx, &d.unwrap(), Some(32), &mut |me, _| {
                me.c.get(L_X + sr);
                me.v(S_I32X4_EXTRACT, &[0]);
                Ok(())
            });
        }
        if matches!(m, "movmskps" | "movmskpd" | "pmovmskb") {
            let s = xreg(&o[1]).unwrap();
            let op = match m {
                "movmskps" => S_I32X4_BITMASK,
                "movmskpd" => S_I64X2_BITMASK,
                _ => S_I8X16_BITMASK,
            };
            return self.wr(cx, &d.unwrap(), Some(32), &mut |me, _| {
                me.c.get(L_X + s);
                me.v(op, &[]);
                Ok(())
            });
        }
        if let Some(&(_, opc)) = IOPS.iter().find(|x| x.0 == m) {
            let dr = dr.unwrap();
            if self.is_scalar_f32(dr) {
                if matches!(m, "xorps" | "xorpd" | "pxor") && xreg(&o[1]) == Some(dr) {
                    self.c.f32c(0.0);
                    self.set_xf(dr);
                    return Ok(());
                }
                let bit_op = match m {
                    "xorps" => XOR,
                    "andps" => AND,
                    _ => OR,
                };
                self.c.get(L_XF + dr);
                self.c.op(0xbc); // i32.reinterpret_f32
                let d_off = self.addr_fold(cx, &o[1].mem, true, cx.m.superopt)?;
                let off = self.c.g + d_off;
                self.c.load(32, Some(off), false);
                self.c.op(bit_op);
                self.c.op(0xbe); // f32.reinterpret_i32
                self.set_xf(dr);
                return Ok(());
            }
            if matches!(m, "xorps" | "xorpd" | "pxor") && xreg(&o[1]) == Some(dr) {
                self.vconst(&[0; 16]);
                self.c.set(L_X + dr);
                return Ok(());
            }
            self.c.get(L_X + dr);
            self.vsrc(cx, &o[1])?;
            self.v(opc, &[]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if matches!(m, "andnps" | "andnpd" | "pandn") {
            let dr = dr.unwrap();
            self.vsrc(cx, &o[1])?;
            self.c.get(L_X + dr);
            self.v(S_ANDNOT, &[]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if m == "pmulhw" {
            let dr = dr.unwrap();
            self.c.get(L_X + dr);
            self.vsrc(cx, &o[1])?;
            self.c.set(L_VB);
            self.c.tee(L_VA);
            self.c.get(L_VB);
            self.v(S_I32X4_EXTMUL_LOW_I16X8_S, &[]);
            self.c.get(L_VA);
            self.c.get(L_VB);
            self.v(S_I32X4_EXTMUL_HIGH_I16X8_S, &[]);
            self.shuf(&[2, 3, 6, 7, 10, 11, 14, 15, 18, 19, 22, 23, 26, 27, 30, 31]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if m == "pmuludq" {
            let dr = dr.unwrap();
            let lanes = [0u8, 1, 2, 3, 8, 9, 10, 11, 0, 0, 0, 0, 0, 0, 0, 0];
            self.c.get(L_X + dr);
            self.c.get(L_X + dr);
            self.shuf(&lanes);
            self.vsrc(cx, &o[1])?;
            self.c.tee(L_VB);
            self.c.get(L_VB);
            self.shuf(&lanes);
            self.v(S_I64X2_EXTMUL_LOW_I32X4_U, &[]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if let Some(&(_, op, w)) = SHIFT.iter().find(|x| x.0 == m) {
            return self.pshift(cx, i, m, op, w, dr.unwrap());
        }
        if m == "pslldq" || m == "psrldq" {
            let dr = dr.unwrap();
            let n = (o[1].imm & 255) as i64;
            let idx: Vec<u8> = (0..16i64)
                .map(|k| if m == "pslldq" { if k >= n { (k - n) as u8 } else { 16 } } else if k + n < 16 { (k + n) as u8 } else { 16 })
                .collect();
            self.c.get(L_X + dr);
            self.vconst(&[0; 16]);
            self.shuf(&idx);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if let Some(&(_, w, hi)) = UNPCK.iter().find(|x| x.0 == m) {
            let dr = dr.unwrap();
            let mut idx = vec![];
            let n = 16 / w;
            for k in 0..n {
                let lane = (k / 2) + if hi == 1 { n / 2 } else { 0 };
                let base = lane * w + if k % 2 == 1 { 16 } else { 0 };
                idx.extend((base..base + w).map(|x| x as u8));
            }
            self.c.get(L_X + dr);
            self.vsrc(cx, &o[1])?;
            self.shuf(&idx);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if m == "shufps" || m == "shufpd" {
            let dr = dr.unwrap();
            let imm = (o[2].imm & 255) as u32;
            let idx: Vec<u8> = if m == "shufps" {
                let lanes = [imm & 3, (imm >> 2) & 3, 4 + ((imm >> 4) & 3), 4 + ((imm >> 6) & 3)];
                lanes.iter().flat_map(|l| (0..4).map(move |b| (4 * l + b) as u8)).collect()
            } else {
                let lanes = [imm & 1, 2 + ((imm >> 1) & 1)];
                lanes.iter().flat_map(|l| (0..8).map(move |b| (8 * l + b) as u8)).collect()
            };
            self.c.get(L_X + dr);
            self.vsrc(cx, &o[1])?;
            self.shuf(&idx);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if matches!(m, "pshufd" | "pshuflw" | "pshufhw") {
            let dr = dr.unwrap();
            let imm = (o[2].imm & 255) as u32;
            let sel: Vec<u32> = (0..4).map(|k| (imm >> (2 * k)) & 3).collect();
            let idx: Vec<u8> = if m == "pshufd" {
                sel.iter().flat_map(|s| (0..4).map(move |b| (4 * s + b) as u8)).collect()
            } else if m == "pshuflw" {
                sel.iter().flat_map(|s| (0..2).map(move |b| (2 * s + b) as u8)).chain(8..16).collect()
            } else {
                (0..8u8).chain(sel.iter().flat_map(|s| (0..2).map(move |b| (8 + 2 * s + b) as u8))).collect()
            };
            if cx.m.superopt {
                if let Some(sr) = xreg(&o[1]) {
                    self.c.get(L_X + sr);
                    self.c.get(L_X + sr);
                    self.shuf(&idx);
                    self.c.set(L_X + dr);
                    return Ok(());
                }
            }
            self.vsrc(cx, &o[1])?;
            self.c.set(L_VA);
            self.c.get(L_VA);
            self.c.get(L_VA);
            self.shuf(&idx);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if m == "pextrw" {
            let s = xreg(&o[1]).unwrap();
            let lane = (o[2].imm & 7) as u8;
            return self.wr(cx, &d.unwrap(), Some(32), &mut |me, _| {
                me.c.get(L_X + s);
                me.v(S_I16X8_EXTRACT_U, &[lane]);
                Ok(())
            });
        }
        if m == "pinsrw" {
            let dr = dr.unwrap();
            self.c.get(L_X + dr);
            self.rd(cx, &o[1], Some(if o[1].t == OT::Mem { 16 } else { 32 }))?;
            self.v(S_I16X8_REPLACE, &[(o[2].imm & 7) as u8]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if FLAGS_M.contains(&m) {
            return self.comis(cx, i, m);
        }
        if m == "stmxcsr" || m == "ldmxcsr" {
            self.addr(cx, &d.unwrap().mem, true)?;
            if m == "stmxcsr" {
                if cx.m.obj {
                    self.c.call(cx.m.f_mxget, false);
                } else {
                    self.c.gget(cx.m.g_mx);
                }
                self.c.stg(32);
            } else {
                self.c.ld(32);
                if cx.m.obj {
                    self.c.call(cx.m.f_mxset, false);
                } else {
                    self.c.gset(cx.m.g_mx);
                }
            }
            return Ok(());
        }
        if m.starts_with("cvt") {
            return self.cvt(cx, i, m, dr);
        }
        if m.starts_with("cmp") {
            return self.cmpp(cx, i, m, dr.unwrap());
        }
        let (root, suf) = m.split_at(m.len() - 2);
        let dr = dr.unwrap();
        if suf == "ps" || suf == "pd" {
            let dbl = suf == "pd";
            if root == "min" || root == "max" {
                self.vsrc(cx, &o[1])?;
                self.c.get(L_X + dr);
                self.v(if dbl { if root == "min" { 0xf6 } else { 0xf7 } } else if root == "min" { 0xea } else { 0xeb }, &[]);
                self.c.set(L_X + dr);
                return Ok(());
            }
            let fast_nan = cx.m.fast_nan && !crate::fc::nan_trace();
            if let Some(f) = fops(root) {
                self.c.get(L_X + dr);
                if !fast_nan {
                    self.c.tee(L_VA);
                }
                self.vsrc(cx, &o[1])?;
                if !fast_nan {
                    self.c.tee(L_VB);
                }
                self.v(if dbl { f.1 } else { f.0 }, &[]);
            } else if matches!(root, "sqrt" | "rcp" | "rsqrt") {
                if fast_nan && root == "sqrt" {
                    self.vsrc(cx, &o[1])?;
                    self.v(if dbl { 0xef } else { 0xe3 }, &[]);
                } else if fast_nan {
                    let one: Vec<u8> = (0..4).flat_map(|_| 1.0f32.to_le_bytes()).collect();
                    self.vconst(&one);
                    self.vsrc(cx, &o[1])?;
                    if root != "rcp" {
                        self.v(if dbl { 0xef } else { 0xe3 }, &[]);
                    }
                    self.v(fops("div").unwrap().0, &[]);
                } else {
                    self.vsrc(cx, &o[1])?;
                    self.c.tee(L_VA);
                    self.c.set(L_VB);
                    if root != "sqrt" {
                        let one: Vec<u8> = (0..4).flat_map(|_| 1.0f32.to_le_bytes()).collect();
                        self.vconst(&one);
                    }
                    self.c.get(L_VA);
                    if root != "rcp" {
                        self.v(if dbl { 0xef } else { 0xe3 }, &[]);
                    }
                    if root != "sqrt" {
                        self.v(fops("div").unwrap().0, &[]);
                    }
                }
            } else {
                return bad(m);
            }
            self.fix_packed(cx, dbl);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if suf == "ss" || suf == "sd" {
            let dbl = suf == "sd";
            let (a, b) = if dbl { (L_FT0, L_FT1) } else { (L_SA, L_SB) };
            let fast_nan = cx.m.fast_nan && !crate::fc::nan_trace();
            let sc_f32 = !dbl && self.is_scalar_f32(dr);
            if !sc_f32 {
                self.c.get(L_X + dr);
            }
            if root == "min" || root == "max" {
                if sc_f32 {
                    self.c.get(L_XF + dr);
                } else {
                    self.c.get(L_X + dr);
                    self.v(if dbl { S_F64X2_EXTRACT } else { S_F32X4_EXTRACT }, &[0]);
                }
                self.c.set(a);
                self.fsrc(cx, &o[1], dbl)?;
                let c = &mut self.c;
                c.set(b);
                c.get(a);
                c.get(b);
                c.get(a);
                c.get(b);
                c.op(if dbl {
                    if root == "min" {
                        F64_LT
                    } else {
                        F64_GT
                    }
                } else if root == "min" {
                    F32_LT
                } else {
                    F32_GT
                });
                c.op(0x1b);
            } else if sc(root).is_some() && root != "sqrt" {
                if sc_f32 {
                    self.c.get(L_XF + dr);
                } else {
                    self.c.get(L_X + dr);
                    self.v(if dbl { S_F64X2_EXTRACT } else { S_F32X4_EXTRACT }, &[0]);
                }
                if !fast_nan {
                    self.c.tee(a);
                }
                self.fsrc(cx, &o[1], dbl)?;
                if !fast_nan {
                    self.c.tee(b);
                }
                let s = sc(root).unwrap();
                self.c.op(if dbl { s.1 } else { s.0 });
                self.fix_scalar(cx, dbl);
            } else if matches!(root, "sqrt" | "rcp" | "rsqrt") {
                if fast_nan && root == "sqrt" {
                    self.fsrc(cx, &o[1], dbl)?;
                    let s = sc("sqrt").unwrap();
                    self.c.op(if dbl { s.1 } else { s.0 });
                } else if fast_nan {
                    self.c.f32c(1.0);
                    self.fsrc(cx, &o[1], dbl)?;
                    if root != "rcp" {
                        let s = sc("sqrt").unwrap();
                        self.c.op(if dbl { s.1 } else { s.0 });
                    }
                    self.c.op(sc("div").unwrap().0);
                } else {
                    self.fsrc(cx, &o[1], dbl)?;
                    self.c.tee(a);
                    self.c.set(b);
                    if root != "sqrt" {
                        self.c.f32c(1.0);
                    }
                    self.c.get(a);
                    if root != "rcp" {
                        let s = sc("sqrt").unwrap();
                        self.c.op(if dbl { s.1 } else { s.0 });
                    }
                    if root != "sqrt" {
                        self.c.op(sc("div").unwrap().0);
                    }
                    self.fix_scalar(cx, dbl);
                }
            } else {
                return bad(m);
            }
            if sc_f32 {
                self.set_xf(dr);
            } else {
                self.v(if dbl { S_F64X2_REPLACE } else { S_F32X4_REPLACE }, &[0]);
                self.c.set(L_X + dr);
            }
            return Ok(());
        }
        bad(m)
    }

    fn pshift(&mut self, cx: &Cx, i: &Ins, m: &str, op: u32, w: u32, dr: u32) -> R<()> {
        let o = &i.ops;
        let arith = m.starts_with("psra");
        if o[1].t == OT::Imm {
            let n = o[1].imm & 255;
            if n >= w as i64 && !arith {
                self.vconst(&[0; 16]);
            } else {
                self.c.get(L_X + dr);
                self.c.i32(n.min(w as i64 - 1));
                self.v(op, &[]);
            }
            self.c.set(L_X + dr);
            return Ok(());
        }
        self.vsrc(cx, &o[1])?;
        self.v(S_I64X2_EXTRACT, &[0]);
        self.c.set(29);
        self.c.get(L_X + dr);
        if arith {
            let c = &mut self.c;
            c.i64(w as i64 - 1);
            c.get(29);
            c.get(29);
            c.i64(w as i64 - 1);
            c.op(0x56);
            c.op(0x1b);
            c.op(0xa7);
            self.v(op, &[]);
        } else {
            self.c.get(29);
            self.c.op(0xa7);
            self.v(op, &[]);
            self.vconst(&[0; 16]);
            let c = &mut self.c;
            c.get(29);
            c.i64(w as i64);
            c.op(0x54);
            c.ops(&[0x1c, 0x01, V128]);
        }
        self.c.set(L_X + dr);
        Ok(())
    }

    fn comis(&mut self, cx: &Cx, i: &Ins, m: &str) -> R<()> {
        let o = &i.ops;
        let dbl = m.ends_with("sd");
        let p = self.prod.get(&i.address).copied();
        if !self.used(p) {
            return Ok(());
        }
        self.fsrc(cx, &o[0], dbl)?;
        if !dbl {
            self.c.op(F64_PROMOTE);
        }
        self.c.set(L_FT0);
        self.fsrc(cx, &o[1], dbl)?;
        if !dbl {
            self.c.op(F64_PROMOTE);
        }
        let c = &mut self.c;
        c.set(L_FT1);
        c.get(L_FT0);
        c.get(L_FT0);
        c.op(F64_NE);
        c.get(L_FT1);
        c.get(L_FT1);
        c.ops(&[F64_NE, 0x72]);
        c.set(L_T2);
        c.get(L_FT0);
        c.get(L_FT1);
        c.op(F64_LT);
        c.get(L_T2);
        c.op(0x72);
        c.set(L_FA);
        c.get(L_FT0);
        c.get(L_FT1);
        c.op(F64_EQ);
        c.get(L_T2);
        c.op(0x72);
        c.set(L_FB);
        c.get(L_T2);
        c.set(L_FR);
        self.spill(p.unwrap())
    }

    fn cmpp(&mut self, cx: &Cx, i: &Ins, m: &str, dr: u32) -> R<()> {
        let o = &i.ops;
        let pred = &m[3..m.len() - 2];
        let suf = &m[m.len() - 2..];
        let dbl = suf == "pd" || suf == "sd";
        if !CMPP.contains(&pred) {
            return bad(m);
        }
        if suf == "ps" || suf == "pd" {
            self.c.get(L_X + dr);
            self.c.set(L_VA);
            self.vsrc(cx, &o[1])?;
            self.c.set(L_VB);
            let k = dbl;
            if pred == "unord" || pred == "ord" {
                let q = fcmp(if pred == "unord" { "neq" } else { "eq" });
                let q = if k { q.1 } else { q.0 };
                self.c.get(L_VA);
                self.c.get(L_VA);
                self.v(q, &[]);
                self.c.get(L_VB);
                self.c.get(L_VB);
                self.v(q, &[]);
                self.v(if pred == "unord" { S_OR } else { S_AND }, &[]);
            } else {
                let base = if pred == "nlt" || pred == "nle" { &pred[1..] } else { pred };
                self.c.get(L_VA);
                self.c.get(L_VB);
                let q = fcmp(base);
                self.v(if k { q.1 } else { q.0 }, &[]);
                if pred == "nlt" || pred == "nle" {
                    self.v(S_NOT, &[]);
                }
            }
            self.c.set(L_X + dr);
            return Ok(());
        }
        let (a, b) = if dbl { (L_FT0, L_FT1) } else { (L_SA, L_SB) };
        self.c.get(L_X + dr);
        self.v(if dbl { S_F64X2_EXTRACT } else { S_F32X4_EXTRACT }, &[0]);
        self.c.set(a);
        self.fsrc(cx, &o[1], dbl)?;
        self.c.set(b);
        self.c.get(L_X + dr);
        if dbl {
            self.c.i64(0);
        } else {
            self.c.i32(0);
        }
        let (eq, ne, lt, le) = if dbl { (F64_EQ, F64_NE, F64_LT, F64_LE) } else { (F32_EQ, F32_NE, F32_LT, F32_LE) };
        let c = &mut self.c;
        if pred == "unord" || pred == "ord" {
            c.get(a);
            c.get(a);
            c.op(if pred == "unord" { ne } else { eq });
            c.get(b);
            c.get(b);
            c.op(if pred == "unord" { ne } else { eq });
            c.op(if pred == "unord" { 0x72 } else { 0x71 });
        } else {
            let base = if pred == "nlt" || pred == "nle" { &pred[1..] } else { pred };
            c.get(a);
            c.get(b);
            c.op(match base {
                "eq" => eq,
                "neq" => ne,
                "lt" => lt,
                _ => le,
            });
            if pred == "nlt" || pred == "nle" {
                c.op(0x45);
            }
        }
        if dbl {
            self.c.ops(&[0xad, 0x7d]);
            self.v(S_I64X2_REPLACE, &[0]);
        } else {
            self.c.op(0x6b);
            self.v(S_I32X4_REPLACE, &[0]);
        }
        self.c.set(L_X + dr);
        Ok(())
    }

    fn f2i(&mut self, cx: &Cx, trunc: bool) {
        let c = &mut self.c;
        if trunc {
            c.op(F64_TRUNC);
        } else {
            c.set(L_DR);
            c.get(L_DR);
            c.op(F64_NEAREST);
            c.set(L_FT1);
            for (rc, op) in [(1, F64_FLOOR), (2, F64_CEIL), (3, F64_TRUNC)] {
                c.get(L_DR);
                c.op(op);
                c.get(L_FT1);
                if cx.m.obj {
                    c.call(cx.m.f_mxget, false);
                } else {
                    c.gget(cx.m.g_mx);
                }
                c.i32(13);
                c.op(0x76);
                c.i32(3);
                c.op(0x71);
                c.i32(rc);
                c.ops(&[0x46, 0x1b]);
                c.set(L_FT1);
            }
            c.get(L_FT1);
        }
        c.set(L_DR);
        c.get(L_DR);
        c.f64(0.0);
        c.get(L_DR);
        c.f64(-2147483648.0);
        c.op(0x66);
        c.get(L_DR);
        c.f64(2147483648.0);
        c.ops(&[0x63, 0x71]);
        c.set(L_T2);
        c.get(L_T2);
        c.ops(&[0x1b, 0xaa]);
        c.i32(0x8000_0000);
        c.get(L_T2);
        c.op(0x1b);
    }

    fn promote_fix(&mut self, cx: &Cx) {
        let c = &mut self.c;
        if cx.m.fast_nan {
            c.op(0xbb);
            return;
        }
        c.tee(L_SA);
        c.op(0xbb);
        c.tee(L_DR);
        c.get(L_DR);
        c.op(F64_NE);
        if cx.m.superopt {
            c.hint(0);
        }
        c.ops(&[0x04, 0x40]);
        c.get(L_SA);
        c.op(0xbc);
        c.set(L_T2);
        c.get(L_T2);
        c.i32(31);
        c.ops(&[0x76, 0xad]);
        c.i64(63);
        c.op(0x86);
        c.i64(0x7ff8_0000_0000_0000);
        c.op(0x84);
        c.get(L_T2);
        c.i32(0x7fffff);
        c.ops(&[0x71, 0xad]);
        c.i64(29);
        c.ops(&[0x86, 0x84, 0xbf]);
        c.set(L_DR);
        c.op(0x0b);
        c.get(L_DR);
    }

    fn demote_fix(&mut self, cx: &Cx) {
        let c = &mut self.c;
        if cx.m.fast_nan {
            c.op(0xb6);
            return;
        }
        c.tee(L_FT0);
        c.op(0xb6);
        c.tee(L_SR);
        c.get(L_SR);
        c.op(F32_NE);
        if cx.m.superopt {
            c.hint(0);
        }
        c.ops(&[0x04, 0x40]);
        c.get(L_FT0);
        c.op(0xbd);
        c.set(29);
        c.get(29);
        c.i64(63);
        c.ops(&[0x88, 0xa7]);
        c.i32(31);
        c.op(0x74);
        c.i32(0x7fc00000);
        c.op(0x72);
        c.get(29);
        c.i64(29);
        c.ops(&[0x88, 0xa7]);
        c.i32(0x7fffff);
        c.ops(&[0x71, 0x72, 0xbe]);
        c.set(L_SR);
        c.op(0x0b);
        c.get(L_SR);
    }

    fn cvt(&mut self, cx: &mut Cx, i: &Ins, m: &str, dr: Option<u32>) -> R<()> {
        let o = &i.ops;
        if m == "cvtsi2ss" || m == "cvtsi2sd" {
            let dr = dr.unwrap();
            let sd = m.ends_with("sd");
            if !sd && self.is_scalar_f32(dr) {
                self.rd(cx, &o[1], Some(32))?;
                self.c.op(0xb2);
                self.set_xf(dr);
                return Ok(());
            }
            self.c.get(L_X + dr);
            self.rd(cx, &o[1], Some(32))?;
            self.c.op(if sd { 0xb7 } else { 0xb2 });
            self.v(if sd { S_F64X2_REPLACE } else { S_F32X4_REPLACE }, &[0]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if matches!(m, "cvttss2si" | "cvttsd2si" | "cvtss2si" | "cvtsd2si") {
            let dbl = m.contains("sd");
            let trunc = m.starts_with("cvtt");
            let s = o[1];
            return self.wr(cx, &o[0], Some(32), &mut |me, cx| {
                me.fsrc(cx, &s, dbl)?;
                if !dbl {
                    me.c.op(0xbb);
                }
                me.f2i(cx, trunc);
                Ok(())
            });
        }
        let dr = dr.unwrap();
        if m == "cvtss2sd" {
            self.c.get(L_X + dr);
            self.fsrc(cx, &o[1], false)?;
            self.promote_fix(cx);
            self.v(S_F64X2_REPLACE, &[0]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if m == "cvtsd2ss" {
            if self.is_scalar_f32(dr) {
                self.fsrc(cx, &o[1], true)?;
                self.demote_fix(cx);
                self.set_xf(dr);
                return Ok(());
            }
            self.c.get(L_X + dr);
            self.fsrc(cx, &o[1], true)?;
            self.demote_fix(cx);
            self.v(S_F32X4_REPLACE, &[0]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if m == "cvtdq2ps" || m == "cvtdq2pd" {
            self.vsrc(cx, &o[1])?;
            self.v(if m == "cvtdq2ps" { S_F32X4_CONVERT_I32X4_S } else { S_F64X2_CONVERT_LOW_I32X4_S }, &[]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        if m == "cvttps2dq" {
            self.vsrc(cx, &o[1])?;
            self.c.tee(L_VA);
            self.v(S_I32X4_TRUNC_SAT_F32X4_S, &[]);
            self.c.i32(0x8000_0000);
            self.v(S_I32SPLAT, &[]);
            self.c.get(L_VA);
            let lo: Vec<u8> = (0..4).flat_map(|_| (-2147483648.0f32).to_le_bytes()).collect();
            let hi: Vec<u8> = (0..4).flat_map(|_| 2147483648.0f32.to_le_bytes()).collect();
            self.vconst(&lo);
            self.v(0x46, &[]);
            self.c.get(L_VA);
            self.vconst(&hi);
            self.v(0x43, &[]);
            self.v(S_AND, &[]);
            self.v(S_BITSELECT, &[]);
            self.c.set(L_X + dr);
            return Ok(());
        }
        self.vsrc(cx, &o[1])?;
        self.c.set(L_VA);
        match m {
            "cvtps2pd" => {
                self.c.get(L_VA);
                for k in 0..2u8 {
                    self.c.get(L_VA);
                    self.v(S_F32X4_EXTRACT, &[k]);
                    self.promote_fix(cx);
                    self.v(S_F64X2_REPLACE, &[k]);
                }
            }
            "cvtpd2ps" => {
                self.vconst(&[0; 16]);
                for k in 0..2u8 {
                    self.c.get(L_VA);
                    self.v(S_F64X2_EXTRACT, &[k]);
                    self.demote_fix(cx);
                    self.v(S_F32X4_REPLACE, &[k]);
                }
            }
            "cvtps2dq" => {
                self.c.get(L_VA);
                for k in 0..4u8 {
                    self.c.get(L_VA);
                    self.v(S_F32X4_EXTRACT, &[k]);
                    self.c.op(0xbb);
                    self.f2i(cx, false);
                    self.v(S_I32X4_REPLACE, &[k]);
                }
            }
            "cvtpd2dq" | "cvttpd2dq" => {
                self.vconst(&[0; 16]);
                for k in 0..2u8 {
                    self.c.get(L_VA);
                    self.v(S_F64X2_EXTRACT, &[k]);
                    self.f2i(cx, m == "cvttpd2dq");
                    self.v(S_I32X4_REPLACE, &[k]);
                }
            }
            _ => return bad(m),
        }
        self.c.set(L_X + dr);
        Ok(())
    }
}

/// bodies of nan32, nan64, fixps, fixpd; obj: (body, relocs, base)
pub fn helpers(f_nan32: u32, obj: bool, g: u32) -> Vec<(Vec<u8>, Vec<Rel>, usize)> {
    let mut out = vec![];
    for w in [32, 64] {
        let mut c = Code::new(g);
        let (abs, inf, q, fr, def): (u64, u64, u64, u64, u64);
        let (and, or, gtu, ne, ges, eqz): (u8, u8, u8, u8, u8, u8);
        if w == 32 {
            (abs, inf, q, fr, def) = (0x7fffffff, 0x7f800000, 0x400000, 0x7fffff, 0xffc00000);
            (and, or, gtu, ne, ges, eqz) = (0x71, 0x72, 0x4b, 0x47, 0x4e, 0x45);
        } else {
            (abs, inf, q, fr, def) = ((1u64 << 63) - 1, 0x7ff0000000000000, 1 << 51, (1 << 52) - 1, 0xfff8000000000000);
            (and, or, gtu, ne, ges, eqz) = (0x83, 0x84, 0x56, 0x52, 0x59, 0x50);
        }
        let k = |c: &mut Code, v: u64| {
            if w == 32 {
                c.i32(v as i64);
            } else {
                c.i64(v as i64);
            }
        };
        for (x, loc) in [(0, 2), (1, 3)] {
            c.get(x);
            k(&mut c, abs);
            c.op(and);
            k(&mut c, inf);
            c.op(gtu);
            c.set(loc);
        }
        c.get(2);
        c.get(3);
        c.ops(&[0x72, 0x45, 0x04, 0x40]);
        if crate::fc::nan_trace() {
            // circular ring of birth VAs: n = [0x1004]; [0x4000 + 4 * (n & 0x1fff)] = [0x1000]; [0x1004] = n + 1
            c.i32(0);
            c.load(32, Some(0x1004), false);
            c.tee(5);
            c.i32(0x1fff);
            c.ops(&[0x71, 0x41, 2, 0x74]);
            c.i32(0);
            c.load(32, Some(0x1000), false);
            c.store(32, Some(0x4000));
            c.i32(0);
            c.get(5);
            c.ops(&[0x41, 1, 0x6a]);
            c.store(32, Some(0x1004));
        }
        k(&mut c, def);
        c.ops(&[0x0f, 0x0b]);
        for (keep, other) in [(0, 3), (1, 2)] {
            c.get(other);
            c.ops(&[0x45, 0x04, 0x40]);
            c.get(keep);
            k(&mut c, q);
            c.ops(&[or, 0x0f, 0x0b]);
        }
        c.get(0);
        k(&mut c, q);
        c.op(and);
        c.get(1);
        k(&mut c, q);
        c.ops(&[and, ne, 0x04, 0x40]);
        c.get(0);
        c.get(1);
        c.get(0);
        k(&mut c, q);
        c.op(and);
        if w == 64 {
            c.ops(&[eqz, 0x45]);
        }
        c.op(0x1b);
        k(&mut c, q);
        c.ops(&[or, 0x0f, 0x0b]);
        for (x, y) in [(0, 1), (1, 0)] {
            c.get(x);
            k(&mut c, fr);
            c.op(and);
            c.get(y);
            k(&mut c, fr);
            c.ops(&[and, gtu, 0x04, 0x40]);
            c.get(x);
            k(&mut c, q);
            c.ops(&[or, 0x0f, 0x0b]);
        }
        c.get(0);
        c.get(1);
        c.get(0);
        k(&mut c, 0);
        c.ops(&[ges, 0x1b]);
        k(&mut c, q);
        c.ops(&[or, 0x0b]);
        let mut body = ul(1);
        uleb(&mut body, if crate::fc::nan_trace() { 4 } else { 2 });
        body.push(0x7f);
        body.extend_from_slice(&c.b);
        let mut full = ul(body.len() as u64);
        full.extend(body);
        out.push((full, vec![], 0));
    }
    for (w, f) in [(32, f_nan32), (64, f_nan32 + 1)] {
        let mut c = Code::new(g);
        if obj {
            c.rel = Some(vec![]);
        }
        let (n, ex, rp) = if w == 32 { (4u8, 0x1bu8, 0x1cu8) } else { (2, 0x1d, 0x1e) };
        for k in 0..n {
            c.get(2);
            for x in [0, 1] {
                c.get(x);
                c.ops(&[0xfd, ex, k]);
            }
            c.call(f, false);
            c.get(2);
            c.ops(&[0xfd, ex, k]);
            c.get(2);
            c.ops(&[0xfd, ex, k]);
            if w == 32 {
                c.i32(0x7fffffff);
                c.op(0x71);
                c.i32(0x7f800000);
                c.op(0x4b);
            } else {
                c.i64(((1u64 << 63) - 1) as i64);
                c.op(0x83);
                c.i64(0x7ff0000000000000);
                c.op(0x56);
            }
            c.op(0x1b);
            c.ops(&[0xfd, rp, k]);
            c.set(2);
        }
        c.get(2);
        c.op(0x0b);
        let mut body = ul(0);
        body.extend_from_slice(&c.b);
        let pre = ul(body.len() as u64);
        let base = pre.len() + 1;
        let mut full = pre;
        full.extend(body);
        out.push((full, c.rel.unwrap_or_default(), base));
    }
    out
}
