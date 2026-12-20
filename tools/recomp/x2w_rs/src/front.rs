#![allow(dead_code)]
//! Front end: the PE image, iced-x86 decode into a capstone-shaped instruction view, and function body discovery
//! (a port of lift.py Lifter.body/table: recursive descent, jump tables, tail calls).
use iced_x86::{ConditionCode, Decoder, DecoderOptions, FlowControl, Instruction, InstructionInfoFactory, Mnemonic, OpAccess, OpKind, Register};
use rustc_hash::{FxHashMap, FxHashSet};
use std::rc::Rc;

#[derive(Debug)]
pub struct Unsup(pub Vec<String>);
pub type R<T> = Result<T, Unsup>;
pub fn bad<T>(s: impl Into<String>) -> R<T> {
    Err(Unsup(vec![s.into()]))
}

// ---- registers: compact ids --------------------------------------------------------------------------------------
// 0..7 eax..edi, 8..15 al cl dl bl ah ch dh bh, 16..23 ax..di, 24..31 xmm0..7, 32..39 mm0..7, 40..47 st0..7,
// 48..53 es cs ss ds fs gs, 255 other
pub const RNONE: u8 = 254;
pub const ROTHER: u8 = 255;
pub const R_FS: u8 = 52;
pub const R_GS: u8 = 53;
pub const R_CS: u8 = 49;

pub fn reg_id(r: Register) -> u8 {
    let x = r as u32;
    let rel = |a: Register| x.wrapping_sub(a as u32);
    if r == Register::None {
        return RNONE;
    }
    if rel(Register::EAX) < 8 {
        return rel(Register::EAX) as u8;
    }
    if rel(Register::AL) < 8 {
        return 8 + rel(Register::AL) as u8;
    }
    if rel(Register::AX) < 8 {
        return 16 + rel(Register::AX) as u8;
    }
    if rel(Register::XMM0) < 8 {
        return 24 + rel(Register::XMM0) as u8;
    }
    if rel(Register::MM0) < 8 {
        return 32 + rel(Register::MM0) as u8;
    }
    if rel(Register::ST0) < 8 {
        return 40 + rel(Register::ST0) as u8;
    }
    if rel(Register::ES) < 6 {
        return 48 + rel(Register::ES) as u8;
    }
    ROTHER
}

pub fn reg_name(id: u8) -> String {
    const R32: [&str; 8] = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"];
    const R8: [&str; 8] = ["al", "cl", "dl", "bl", "ah", "ch", "dh", "bh"];
    const R16: [&str; 8] = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"];
    const SEG: [&str; 6] = ["es", "cs", "ss", "ds", "fs", "gs"];
    match id {
        0..=7 => R32[id as usize].into(),
        8..=15 => R8[id as usize - 8].into(),
        16..=23 => R16[id as usize - 16].into(),
        24..=31 => format!("xmm{}", id - 24),
        32..=39 => format!("mm{}", id - 32),
        40..=47 => format!("st({})", id - 40),
        48..=53 => SEG[id as usize - 48].into(),
        _ => "other".into(),
    }
}

/// the 32-bit register a sub-register lives in (lift.py LO8/HI8/R16)
pub fn reg32_of(id: u8) -> u8 {
    match id {
        0..=7 => id,
        8..=15 => (id - 8) & 3,
        16..=23 => id - 16,
        _ => id,
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum OT {
    Reg,
    Imm,
    Mem,
}

#[derive(Clone, Copy, Debug)]
pub struct MemOp {
    pub base: u8,  // RNONE if absent
    pub index: u8, // RNONE if absent
    pub scale: u8,
    pub disp: i64,
    pub seg: u8, // explicit segment override (RNONE if none)
}

#[derive(Clone, Copy, Debug)]
pub struct Op {
    pub t: OT,
    pub reg: u8,
    pub imm: i64,
    pub mem: MemOp,
    pub size: u8,
}

/// condition codes in iced order: o no b ae e ne be a s ns p np l ge le g
pub const CC_NAMES: [&str; 16] = ["o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g"];
pub const CC_O: u8 = 0;
pub const CC_NO: u8 = 1;
pub const CC_B: u8 = 2;
pub const CC_AE: u8 = 3;
pub const CC_E: u8 = 4;
pub const CC_NE: u8 = 5;
pub const CC_BE: u8 = 6;
pub const CC_A: u8 = 7;
pub const CC_S: u8 = 8;
pub const CC_NS: u8 = 9;
pub const CC_P: u8 = 10;
pub const CC_NP: u8 = 11;
pub const CC_L: u8 = 12;
pub const CC_GE: u8 = 13;
pub const CC_LE: u8 = 14;
pub const CC_G: u8 = 15;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Cls {
    Other,
    Jcc(u8),
    Setcc(u8),
    Cmov(u8),
}

pub struct Ins {
    pub address: u32,
    pub size: u32,
    pub bytes: [u8; 16],
    pub mn: Mnemonic,
    pub cls: Cls,
    /// rep prefix of a string instruction: 0 none, 1 rep/repe, 2 repne
    pub rep: u8,
    pub ops: Vec<Op>,
    pub opc0: u8,
    pub fc: FlowControl,
    /// SSE cmp pseudo-op predicate (cmpps/cmppd/cmpss/cmpsd with imm < 8), else 255
    pub cmp_pred: u8,
    /// far jmp/call (capstone "ljmp"/"lcall": never lowered)
    pub far: bool,
    /// x86 LOCK prefix (0xF0)
    pub lock: bool,
    /// bitmasks over GPRs 0..7 read / written by this instruction (for P1-TURBO slim ABI analysis)
    pub gpr_r: u8,
    pub gpr_w: u8,
}

pub const STRING_OPC: [u8; 10] = [0xa4, 0xa5, 0xa6, 0xa7, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf];

impl Ins {
    pub fn is_string(&self) -> bool {
        (0xa4..=0xaf).contains(&self.opc0) && !matches!(self.opc0, 0xa8 | 0xa9)
    }
    pub fn name(&self) -> String {
        if self.far {
            return if self.mn == Mnemonic::Call { "lcall".into() } else { "ljmp".into() };
        }
        format!("{:?}", self.mn).to_lowercase()
    }
    pub fn end(&self) -> u32 {
        self.address.wrapping_add(self.size)
    }
}

fn op_of(ins: &Instruction, k: u32) -> Op {
    let none = MemOp { base: RNONE, index: RNONE, scale: 1, disp: 0, seg: RNONE };
    let mut o = Op { t: OT::Imm, reg: RNONE, imm: 0, mem: none, size: 0 };
    let osz = || -> u8 {
        // operand size of the instruction: the size of operand 0 when it is a register/memory
        match ins.op_kind(0) {
            OpKind::Register => reg_size(ins.op_register(0)),
            OpKind::Memory => ins.memory_size().size() as u8,
            _ => 4,
        }
    };
    match ins.op_kind(k) {
        OpKind::Register => {
            let r = ins.op_register(k);
            o.t = OT::Reg;
            o.reg = reg_id(r);
            o.size = reg_size(r);
        }
        OpKind::NearBranch16 | OpKind::NearBranch32 | OpKind::NearBranch64 => {
            o.imm = ins.near_branch_target() as i64;
            o.size = 4;
        }
        OpKind::FarBranch16 | OpKind::FarBranch32 => {
            o.imm = ins.far_branch32() as i64;
            o.size = 4;
        }
        OpKind::Immediate8 => {
            o.imm = ins.immediate8() as i64;
            o.size = 1;
        }
        OpKind::Immediate8_2nd => {
            o.imm = ins.immediate8_2nd() as i64;
            o.size = 1;
        }
        OpKind::Immediate16 => {
            o.imm = ins.immediate16() as i64;
            o.size = 2;
        }
        OpKind::Immediate32 => {
            o.imm = ins.immediate32() as i64;
            o.size = 4;
        }
        OpKind::Immediate8to16 | OpKind::Immediate8to32 => {
            let sz = if ins.op_kind(k) == OpKind::Immediate8to16 { 2 } else { 4 };
            let v = ins.immediate8() as i8 as i64;
            // capstone: logic ops show the masked value, others the signed one
            o.imm = if matches!(ins.mnemonic(), Mnemonic::And | Mnemonic::Or | Mnemonic::Xor) {
                v & if sz == 2 { 0xffff } else { 0xffff_ffff }
            } else {
                v
            };
            o.size = if k == 0 { sz } else { osz().max(1) };
        }
        OpKind::Memory => {
            o.t = OT::Mem;
            o.mem.base = reg_id(ins.memory_base());
            o.mem.index = reg_id(ins.memory_index());
            o.mem.scale = ins.memory_index_scale() as u8;
            o.mem.disp = ins.memory_displacement32() as i32 as i64;
            o.mem.seg = reg_id(ins.segment_prefix());
            o.size = ins.memory_size().size() as u8;
        }
        OpKind::MemorySegSI | OpKind::MemorySegESI | OpKind::MemorySegDI | OpKind::MemorySegEDI => {
            o.t = OT::Mem;
            o.mem.base = 6; // esi
            if matches!(ins.op_kind(k), OpKind::MemorySegDI | OpKind::MemorySegEDI) {
                o.mem.base = 7;
            }
            o.mem.seg = reg_id(ins.segment_prefix());
            o.size = ins.memory_size().size() as u8;
        }
        OpKind::MemoryESDI | OpKind::MemoryESEDI => {
            o.t = OT::Mem;
            o.mem.base = 7;
            o.mem.seg = 48; // es
            o.size = ins.memory_size().size() as u8;
        }
        _ => {
            o.t = OT::Imm;
        }
    }
    o
}

fn reg_size(r: Register) -> u8 {
    let id = reg_id(r);
    match id {
        0..=7 => 4,
        8..=15 => 1,
        16..=23 => 2,
        24..=31 => 16,
        32..=39 => 8,
        40..=47 => 10,
        48..=53 => 2,
        _ => 4,
    }
}

fn cc_idx(c: ConditionCode) -> u8 {
    (c as u8).wrapping_sub(1)
}

pub fn decode_at(img: &[u8], base: u32, a: u32) -> Option<Ins> {
    let mut fac = InstructionInfoFactory::new();
    decode_at_with(img, base, a, Some(&mut fac))
}

pub fn decode_at_fast(img: &[u8], base: u32, a: u32) -> bool {
    let Some(o) = a.checked_sub(base) else { return false };
    let o = o as usize;
    let end = (o + 16).min(img.len());
    if o >= end {
        return false;
    }
    let mut dec = Decoder::with_ip(32, &img[o..end], a as u64, DecoderOptions::NONE);
    !dec.decode().is_invalid()
}

pub fn decode_at_with(img: &[u8], base: u32, a: u32, fac: Option<&mut InstructionInfoFactory>) -> Option<Ins> {
    let o = a.checked_sub(base)? as usize;
    let end = (o + 16).min(img.len());
    if o >= end {
        return None;
    }
    let bytes = &img[o..end];
    let mut dec = Decoder::with_ip(32, bytes, a as u64, DecoderOptions::NONE);
    let ins = dec.decode();
    if ins.is_invalid() {
        return None;
    }
    let (mut gpr_r, mut gpr_w) = (0u8, 0u8);
    if let Some(f) = fac {
        let info = f.info(&ins);
        for ur in info.used_registers() {
            let rid = reg_id(ur.register());
            if rid <= 23 {
                let g = reg32_of(rid);
                let bit = 1u8 << g;
                match ur.access() {
                    OpAccess::Read | OpAccess::CondRead => gpr_r |= bit,
                    OpAccess::Write | OpAccess::CondWrite => {
                        gpr_w |= bit;
                        if rid >= 8 {
                            gpr_r |= bit; // partial-reg write preserves upper bits -> reads full reg
                        }
                    }
                    OpAccess::ReadWrite | OpAccess::ReadCondWrite => {
                        gpr_r |= bit;
                        gpr_w |= bit;
                    }
                    _ => {}
                }
            }
        }
    }
    let size = ins.len() as u32;
    let mut b16 = [0u8; 16];
    b16[..size as usize].copy_from_slice(&bytes[..size as usize]);
    let mut k = 0;
    while k < size as usize && matches!(b16[k], 0x66 | 0x67 | 0x2e | 0x36 | 0x3e | 0x26 | 0x64 | 0x65 | 0xf0 | 0xf2 | 0xf3) {
        k += 1;
    }
    let opc0 = if k < size as usize { b16[k] } else { 0 };
    let mn = ins.mnemonic();
    let cc = ins.condition_code();
    let cls = if cc == ConditionCode::None {
        Cls::Other
    } else if matches!(ins.flow_control(), FlowControl::ConditionalBranch) && !matches!(mn, Mnemonic::Loop | Mnemonic::Loope | Mnemonic::Loopne | Mnemonic::Jecxz | Mnemonic::Jcxz) {
        Cls::Jcc(cc_idx(cc))
    } else if format_is(mn, "Set") {
        Cls::Setcc(cc_idx(cc))
    } else if format_is(mn, "Cmov") {
        Cls::Cmov(cc_idx(cc))
    } else {
        Cls::Other
    };
    let mut ops: Vec<Op> = (0..ins.op_count()).map(|k| op_of(&ins, k)).collect();
    let far_imm = matches!(ins.op_kind(0), OpKind::FarBranch16 | OpKind::FarBranch32);
    let far = far_imm
        || matches!(ins.code(), iced_x86::Code::Jmp_m1616 | iced_x86::Code::Call_m1616); // capstone: FF /3,/5 with 32-bit opsize stay plain "jmp"/"call"
    if far_imm {
        // capstone: ljmp/lcall imm16:imm32 -> operands [selector, offset]
        let none = MemOp { base: RNONE, index: RNONE, scale: 1, disp: 0, seg: RNONE };
        ops = vec![
            Op { t: OT::Imm, reg: RNONE, imm: ins.far_branch_selector() as i64, mem: none, size: 2 },
            Op { t: OT::Imm, reg: RNONE, imm: ins.far_branch32() as i64, mem: none, size: 4 },
        ];
    }
    let mut cmp_pred = 255u8;
    if matches!(mn, Mnemonic::Cmpps | Mnemonic::Cmppd | Mnemonic::Cmpss) || (mn == Mnemonic::Cmpsd && opc0 == 0x0f) {
        if let Some(last) = ops.last() {
            if last.t == OT::Imm && last.imm < 8 {
                cmp_pred = last.imm as u8;
                ops.pop();
            }
        }
    }
    let rep = if (0xa4..=0xaf).contains(&opc0) && !matches!(opc0, 0xa8 | 0xa9) {
        if ins.has_repne_prefix() {
            2
        } else if ins.has_rep_prefix() || ins.has_repe_prefix() {
            1
        } else {
            0
        }
    } else {
        0
    };
    Some(Ins { address: a, size, bytes: b16, mn, cls, rep, ops, opc0, fc: ins.flow_control(), cmp_pred, far, lock: ins.has_lock_prefix(), gpr_r, gpr_w })
}

fn format_is(mn: Mnemonic, prefix: &str) -> bool {
    // only called for instructions with a condition code: setcc / cmovcc / fcmovcc
    let s = format!("{:?}", mn);
    s.starts_with(prefix)
}

// ---- PE image --------------------------------------------------------------------------------------------------

pub struct Image {
    pub base: u32,
    pub img: Vec<u8>,
    pub exec_ranges: Vec<(u32, u32)>,
    pub t0: u32,
    pub t1: u32,
    pub iat: FxHashSet<u32>,
    /// Return sites seen on a thread stopped in a blocking wait (`live` lines of the late list, host/snap.c snap_check_stack).
    pub live: FxHashSet<u32>,
    pub ata: Vec<u32>, // addr_taken_aligned, sorted
    pub funcs: FxHashMap<u32, u8>, // 0 data, 1 call, 2 entry
    pub real: Vec<u32>,            // sorted real entries (call/entry)
    pub call_sites: std::sync::OnceLock<FxHashMap<u32, Vec<(u32, u32)>>>,
}

fn u16a(d: &[u8], o: usize) -> u32 {
    u16::from_le_bytes([d[o], d[o + 1]]) as u32
}
fn u32a(d: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([d[o], d[o + 1], d[o + 2], d[o + 3]])
}

impl Image {
    pub fn load(exe: &str, tsv: &str) -> Image {
        Self::load_with_extra(exe, tsv, None)
    }

    pub fn load_with_extra(exe: &str, tsv: &str, extra_tsv: Option<&str>) -> Image {
        let data = std::fs::read(exe).expect("read exe");
        let pe = u32a(&data, 0x3c) as usize;
        assert_eq!(&data[pe..pe + 4], b"PE\0\0");
        let nsec = u16a(&data, pe + 6) as usize;
        let optsz = u16a(&data, pe + 20) as usize;
        let opt = pe + 24;
        let base = u32a(&data, opt + 28);
        let al = u32a(&data, opt + 32);
        let size_hdr = u32a(&data, opt + 60) as usize;
        let ndirs = u32a(&data, opt + 92) as usize;
        let sec0 = opt + optsz;
        struct Sec {
            va: u32,
            vs: u32,
            rs: u32,
            rp: u32,
            ch: u32,
        }
        let secs: Vec<Sec> = (0..nsec)
            .map(|k| {
                let s = sec0 + 40 * k;
                Sec { vs: u32a(&data, s + 8), va: u32a(&data, s + 12), rs: u32a(&data, s + 16), rp: u32a(&data, s + 20), ch: u32a(&data, s + 36) }
            })
            .collect();
        // pefile get_memory_mapped_image: headers, then each section's raw data at its VA
        let raw_of = |s: &Sec| -> &[u8] {
            let a = s.rp as usize;
            let b = (s.rp as usize + s.rs as usize).min(data.len());
            if a >= data.len() {
                &[]
            } else {
                &data[a..b]
            }
        };
        let mut img: Vec<u8> = data[..size_hdr.min(data.len())].to_vec();
        for s in &secs {
            let raw = raw_of(s);
            let va = s.va as usize;
            if img.len() < va {
                img.resize(va, 0);
            }
            if img.len() < va + raw.len() {
                img.resize(va + raw.len(), 0);
            }
            img[va..va + raw.len()].copy_from_slice(raw);
        }
        let mut exec_ranges = vec![];
        for s in &secs {
            if s.ch & 0x2000_0000 != 0 {
                let alv = (s.vs + al - 1) / al * al;
                exec_ranges.push((base + s.va, base + s.va + s.vs.max(s.rs.min(alv))));
            }
        }
        let t0 = exec_ranges.iter().map(|r| r.0).min().unwrap();
        let t1 = exec_ranges.iter().map(|r| r.1).max().unwrap();
        let in_text = |a: u32| exec_ranges.iter().any(|&(lo, hi)| lo <= a && a < hi);
        // imports: IAT slot addresses
        let mut iat = FxHashSet::default();
        if ndirs > 1 {
            let irva = u32a(&data, opt + 96 + 8) as usize;
            if irva != 0 {
                let rd = |rva: usize| -> u32 { u32a(&img, rva) };
                let mut d = irva;
                loop {
                    let oft = rd(d) as usize;
                    let name = rd(d + 12);
                    let ft = rd(d + 16) as usize;
                    if name == 0 && ft == 0 {
                        break;
                    }
                    let thunks = if oft != 0 { oft } else { ft };
                    let mut j = 0;
                    loop {
                        let v = rd(thunks + 4 * j);
                        if v == 0 {
                            break;
                        }
                        iat.insert(base + (ft + 4 * j) as u32);
                        j += 1;
                    }
                    d += 20;
                }
            }
        }
        // address-taken code (aligned view of the non-exec sections' raw data)
        let mut ata = FxHashSet::default();
        for s in &secs {
            if s.ch & 0x2000_0000 != 0 {
                continue;
            }
            let raw = raw_of(s);
            for c in raw.chunks_exact(4) {
                let v = u32::from_le_bytes([c[0], c[1], c[2], c[3]]);
                if t0 <= v && v < t1 && in_text(v) {
                    ata.insert(v);
                }
            }
        }
        let mut ata: Vec<u32> = ata.into_iter().collect();
        ata.sort_unstable();
        let mut funcs = FxHashMap::default();
        let mut live = FxHashSet::default();
        let mut load_tsv = |path: &str| {
            for line in std::fs::read_to_string(path).expect("read tsv").lines() {
                let line = line.trim();
                if line.is_empty() || line.starts_with('#') {
                    continue;
                }
                let mut it = line.split_whitespace();
                if let (Some(a), Some(k)) = (it.next(), it.next()) {
                    if let Ok(a) = u32::from_str_radix(a, 16) {
                        if k == "live" {
                            live.insert(a);
                            continue;
                        }
                        funcs.insert(a, match k {
                            "call" => 1,
                            "entry" => 2,
                            _ => 0,
                        });
                    }
                }
            }
        };
        load_tsv(tsv);
        if let Some(ex) = extra_tsv {
            if std::path::Path::new(ex).is_file() {
                load_tsv(ex);
            }
        }
        let mut real: Vec<u32> = funcs.iter().filter(|(_, &k)| k != 0).map(|(&a, _)| a).collect();
        real.sort_unstable();
        Image { base, img, exec_ranges, t0, t1, iat, live, ata, funcs, real, call_sites: std::sync::OnceLock::new() }
    }

    /// Candidate direct `call rel32` sites targeting `target`: `(enclosing_func_entry, call_site_va)`.
    /// Lazily scanned once per Image from raw executable bytes; callers verify `site` is a decoded `M::Call`.
    pub fn direct_call_sites(&self, target: u32) -> &[(u32, u32)] {
        let map = self.call_sites.get_or_init(|| {
            let mut entries: Vec<u32> = self.funcs.keys().copied().collect();
            entries.sort_unstable();
            let mut m: FxHashMap<u32, Vec<(u32, u32)>> = FxHashMap::default();
            if entries.is_empty() {
                return m;
            }
            for &(lo, hi) in &self.exec_ranges {
                let start = lo.saturating_sub(self.base) as usize;
                let end = (hi.saturating_sub(self.base) as usize).min(self.img.len());
                if end < start + 5 {
                    continue;
                }
                let slice = &self.img[start..end];
                for off in 0..=slice.len() - 5 {
                    if slice[off] != 0xE8 {
                        continue;
                    }
                    let site = lo + off as u32;
                    let rel = i32::from_le_bytes([slice[off + 1], slice[off + 2], slice[off + 3], slice[off + 4]]);
                    let tgt = site.wrapping_add(5).wrapping_add(rel as u32);
                    if self.funcs.contains_key(&tgt) {
                        let idx = entries.partition_point(|&e| e <= site);
                        if idx > 0 {
                            m.entry(tgt).or_default().push((entries[idx - 1], site));
                        }
                    }
                }
            }
            m
        });
        map.get(&target).map(|v| v.as_slice()).unwrap_or(&[])
    }
    #[inline]
    pub fn in_text(&self, a: u32) -> bool {
        self.exec_ranges.iter().any(|&(lo, hi)| lo <= a && a < hi)
    }
    #[inline]
    pub fn in_image(&self, a: i64) -> bool {
        a >= self.base as i64 && a < self.base as i64 + self.img.len() as i64
    }
    pub fn u32(&self, a: i64) -> u32 {
        u32a(&self.img, (a - self.base as i64) as usize)
    }
    pub fn u8(&self, a: i64) -> u8 {
        self.img[(a - self.base as i64) as usize]
    }
    #[inline]
    pub fn is_func(&self, a: u32) -> bool {
        matches!(self.funcs.get(&a), Some(1) | Some(2))
    }
    #[inline]
    pub fn is_addr_taken(&self, a: u32) -> bool {
        self.ata.binary_search(&a).is_ok()
    }
    /// the next real function entry above a
    pub fn entry_after(&self, a: u32) -> Option<u32> {
        let k = self.real.partition_point(|&x| x <= a);
        self.real.get(k).copied()
    }
    pub fn table(&self, at: i64, n: Option<i64>) -> Vec<u32> {
        let mut out = vec![];
        let cnt = n.unwrap_or(1024);
        let mut k = 0i64;
        while k < cnt {
            if !self.in_image(at + 4 * k + 3) {
                break;
            }
            let v = self.u32(at + 4 * k);
            if self.t0 <= v && v < self.t1 {
                out.push(v);
            } else if n.is_none() {
                break;
            }
            k += 1;
        }
        out
    }
}

// ---- per-thread decoder cache + body discovery -------------------------------------------------------------------

pub struct Lifter<'a> {
    pub im: &'a Image,
    cache: FxHashMap<u32, Option<Rc<Ins>>>,
    fac: InstructionInfoFactory,
}

pub struct Body {
    pub seen: FxHashMap<u32, Rc<Ins>>,
    pub order: Vec<u32>,
    pub switches: FxHashMap<u32, Vec<u32>>,
}

impl<'a> Lifter<'a> {
    pub fn new(im: &'a Image) -> Self {
        Lifter { im, cache: FxHashMap::default(), fac: InstructionInfoFactory::new() }
    }
    pub fn insn(&mut self, a: u32) -> Option<Rc<Ins>> {
        if let Some(x) = self.cache.get(&a) {
            return x.clone();
        }
        let r = if !self.im.in_text(a) { None } else { decode_at_with(&self.im.img, self.im.base, a, Some(&mut self.fac)).map(Rc::new) };
        if self.cache.len() > 400_000 {
            self.cache.clear();
        }
        self.cache.insert(a, r.clone());
        r
    }

    pub fn body(&mut self, entry: u32) -> R<Body> {
        let im = self.im;
        let mut seen: FxHashMap<u32, Rc<Ins>> = FxHashMap::default();
        let mut order = vec![];
        let mut todo = vec![entry];
        let mut switches: FxHashMap<u32, Vec<u32>> = FxHashMap::default();
        let mut badset: FxHashSet<u32> = FxHashSet::default();
        let mut labels_added = false;
        // last_cmp: (kind 0 plain / 1 "-" / 2 "-?", reg id) -> bound (None for "-?")
        while let Some(mut a) = todo.pop() {
            let mut last_cmp: Vec<((u8, u8), Option<i64>)> = vec![];
            fn get(lc: &[((u8, u8), Option<i64>)], k: (u8, u8)) -> Option<Option<i64>> {
                lc.iter().find(|x| x.0 == k).map(|x| x.1)
            }
            fn put(lc: &mut Vec<((u8, u8), Option<i64>)>, k: (u8, u8), v: Option<i64>) {
                if let Some(x) = lc.iter_mut().find(|x| x.0 == k) {
                    x.1 = v;
                } else {
                    lc.push((k, v));
                }
            }
            fn pop(lc: &mut Vec<((u8, u8), Option<i64>)>, k: (u8, u8)) -> Option<Option<i64>> {
                let p = lc.iter().position(|x| x.0 == k)?;
                Some(lc.remove(p).1)
            }
            while !seen.contains_key(&a) && !badset.contains(&a) {
                if seen.len() > 60000 {
                    return bad("function too big");
                }
                let i = match self.insn(a) {
                    None => {
                        badset.insert(a);
                        break;
                    }
                    Some(i) => i,
                };
                seen.insert(a, i.clone());
                order.push(a);
                let mn = i.mn;
                let op = i.ops.first().copied();
                let imm1 = i.ops.len() > 1 && i.ops[1].t == OT::Imm;
                let opreg = op.map(|o| o.t == OT::Reg).unwrap_or(false);
                if mn == Mnemonic::Cmp && opreg && imm1 {
                    put(&mut last_cmp, (0, op.unwrap().reg), Some(i.ops[1].imm));
                } else if mn == Mnemonic::Movzx && opreg && i.ops[1].t == OT::Mem {
                    let mm = i.ops[1].mem;
                    let dst = op.unwrap().reg;
                    pop(&mut last_cmp, (0, dst));
                    if i.ops[1].size == 1 && mm.base != RNONE && mm.index == RNONE {
                        if let Some(Some(v)) = get(&last_cmp, (0, mm.base)) {
                            let n = v + 1;
                            if im.in_image(mm.disp) && im.in_image(mm.disp + n) {
                                if n <= 0 {
                                    return bad("emitter-error:ValueError:max() arg is an empty sequence");
                                }
                                let mx = (0..n).map(|k| im.u8(mm.disp + k) as i64).max().unwrap();
                                put(&mut last_cmp, (0, dst), Some(mx));
                            }
                        }
                    }
                } else if mn == Mnemonic::And && opreg && imm1 && (i.ops[1].imm & (i.ops[1].imm + 1)) == 0 {
                    put(&mut last_cmp, (0, op.unwrap().reg), Some(i.ops[1].imm));
                } else if mn == Mnemonic::Neg && opreg && get(&last_cmp, (0, op.unwrap().reg)).is_some() {
                    let r = op.unwrap().reg;
                    let v = pop(&mut last_cmp, (0, r)).unwrap();
                    put(&mut last_cmp, (1, r), v);
                } else if mn == Mnemonic::Neg && opreg {
                    put(&mut last_cmp, (2, op.unwrap().reg), None);
                } else if opreg && !matches!(mn, Mnemonic::Cmp | Mnemonic::Test | Mnemonic::Push) && !mnem_starts_j(mn) {
                    let r = reg32_of(op.unwrap().reg);
                    pop(&mut last_cmp, (0, r));
                    pop(&mut last_cmp, (1, r));
                    pop(&mut last_cmp, (2, r));
                }
                if (mn == Mnemonic::Call && !i.far) || matches!(mn, Mnemonic::Mul | Mnemonic::Div | Mnemonic::Imul | Mnemonic::Idiv | Mnemonic::Cdq | Mnemonic::Lodsb | Mnemonic::Lodsd) {
                    last_cmp.clear();
                }
                if i.fc == FlowControl::Return || matches!(mn, Mnemonic::Hlt | Mnemonic::Int3 | Mnemonic::Ud2 | Mnemonic::Iretd | Mnemonic::Retf | Mnemonic::Int | Mnemonic::Int1 | Mnemonic::Into) {
                    break;
                }
                let is_jump = matches!(i.fc, FlowControl::UnconditionalBranch | FlowControl::ConditionalBranch | FlowControl::IndirectBranch)
                    || matches!(mn, Mnemonic::Loop | Mnemonic::Loope | Mnemonic::Loopne | Mnemonic::Jecxz);
                if is_jump {
                    let op = op.unwrap();
                    if op.t == OT::Imm {
                        let t = op.imm as u32;
                        let tail = t != entry && im.is_func(t);
                        if !tail {
                            todo.push(t);
                        }
                        if mn == Mnemonic::Jmp && !i.far {
                            break;
                        }
                    } else {
                        let mm = if op.t == OT::Mem { Some(op.mem) } else { None };
                        if let Some(m) = mm {
                            if m.base == RNONE && m.index == RNONE && m.disp >= 0 && im.iat.contains(&(m.disp as u32)) {
                                break;
                            }
                        }
                        if !labels_added {
                            labels_added = true;
                            let nxt = im.entry_after(entry).unwrap_or(im.t1);
                            let k0 = im.ata.partition_point(|&x| x <= entry);
                            let k1 = im.ata.partition_point(|&x| x < nxt);
                            for &t in &im.ata[k0..k1.max(k0)] {
                                if !im.is_func(t) {
                                    todo.push(t);
                                }
                            }
                        }
                        if let Some(m) = mm {
                            if m.base == RNONE && m.index != RNONE && m.scale == 4 {
                                let r = m.index;
                                let n = get(&last_cmp, (0, r)).flatten();
                                let tg = if n.is_none() && get(&last_cmp, (1, r)).is_some() {
                                    let v = get(&last_cmp, (1, r)).unwrap().unwrap_or(0);
                                    im.table(m.disp - 4 * v, Some(v + 1))
                                } else if n.is_none() && get(&last_cmp, (2, r)).is_some() {
                                    let mut k = 0i64;
                                    while k < 32 && im.in_image(m.disp - 4 * (k + 1)) && {
                                        let v = im.u32(m.disp - 4 * (k + 1));
                                        (v as i64 - a as i64).abs() < 0x400 && im.t0 <= v && v < im.t1
                                    } {
                                        k += 1;
                                    }
                                    im.table(m.disp - 4 * k, Some(k + 1))
                                } else {
                                    im.table(m.disp, n.map(|n| n + 1))
                                };
                                for &t in &tg {
                                    if !(t != entry && im.is_func(t)) {
                                        todo.push(t);
                                    }
                                }
                                switches.insert(a, tg);
                            }
                        }
                        break;
                    }
                }
                a = i.end();
            }
        }
        Ok(Body { seen, order, switches })
    }
}

fn mnem_starts_j(mn: Mnemonic) -> bool {
    matches!(
        mn,
        Mnemonic::Jmp | Mnemonic::Jo | Mnemonic::Jno | Mnemonic::Jb | Mnemonic::Jae | Mnemonic::Je | Mnemonic::Jne | Mnemonic::Jbe | Mnemonic::Ja | Mnemonic::Js | Mnemonic::Jns | Mnemonic::Jp | Mnemonic::Jnp | Mnemonic::Jl | Mnemonic::Jge | Mnemonic::Jle | Mnemonic::Jg | Mnemonic::Jecxz | Mnemonic::Jcxz | Mnemonic::Jmpe
    )
}
