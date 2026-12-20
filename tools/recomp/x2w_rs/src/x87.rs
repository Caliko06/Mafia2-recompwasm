//! x87 semantics decoded from the opcode bytes (x86_to_wasm.py x87_sem).
use crate::front::{bad, Ins, R};

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum MK {
    F32,
    F64,
    I16,
    I32,
    I64,
    I16T,
    I32T,
    I64T,
    /// m80: decoded for its stack effect only (x87 signatures); the emitter refuses it, so the function stays lifted C
    F80,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Src {
    St(u8),
    M(MK),
    Zero,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum AOp {
    Add,
    Mul,
    Sub,
    Div,
}

impl AOp {
    pub fn opcode(self) -> u8 {
        match self {
            Self::Add => F64_ADD,
            Self::Mul => F64_MUL,
            Self::Sub => F64_SUB,
            Self::Div => F64_DIV,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum UOp {
    Neg,
    Abs,
    Sqrt,
    Rnd,
}

/// math import index into MATH = sin cos tan atan2 log2 exp2m1 fmod
pub const MATH: [&str; 7] = ["sin", "cos", "tan", "atan2", "log2", "exp2m1", "fmod"];
pub const M_SIN: usize = 0;
pub const M_COS: usize = 1;
pub const M_TAN: usize = 2;
pub const M_ATAN2: usize = 3;
pub const M_LOG2: usize = 4;
pub const M_EXP2M1: usize = 5;
pub const M_FMOD: usize = 6;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum XOp {
    Nop,
    Fnclex,
    LdM(MK),
    LdSt(u8),
    LdC(f64),
    StM(MK),
    StSt(u8),
    Fxch(u8),
    Arith { dst: u8, a: Src, b: Src, o: AOp },
    Un(UOp),
    Math1(usize),
    Fsincos,
    Fptan,
    Fpatan,
    Fyl2x,
    /// compare: flags=false -> status word (sw), true -> EFLAGS (fcomi)
    Cmp { src: Src, flags: bool },
    Fxam,
    FnstswAx,
    FnstswM,
    Fldcw,
    Fnstcw,
    Fcmov { k: u8, cc: u8 },
}

#[derive(Clone, Copy, Debug)]
pub struct Xs {
    pub op: XOp,
    pub need: i32,
    pub delta: i32,
}

fn x(op: XOp, need: i32, delta: i32) -> R<Option<Xs>> {
    Ok(Some(Xs { op, need, delta }))
}

use crate::front::*;

pub fn x87_sem(i: &Ins) -> R<Option<Xs>> {
    let b = &i.bytes[..i.size as usize];
    let mut k = 0;
    while k < b.len() && matches!(b[k], 0x66 | 0x67 | 0x2e | 0x36 | 0x3e | 0x26 | 0x64 | 0x65 | 0xf0 | 0xf2 | 0xf3) {
        k += 1;
    }
    if k < b.len() && b[k] == 0x9b {
        return x(XOp::Nop, 0, 0);
    }
    if k + 1 >= b.len() || !(0xd8..=0xdf).contains(&b[k]) {
        return Ok(None);
    }
    let (op, modrm) = (b[k], b[k + 1]);
    let (md, reg, rm) = (modrm >> 6, (modrm >> 3) & 7, modrm & 7);
    let badx = || -> R<Option<Xs>> { bad(format!("x87:{}", i.name())) };
    let arith = |r: u8| -> Option<AOp> {
        match r {
            0 => Some(AOp::Add),
            1 => Some(AOp::Mul),
            4 | 5 => Some(AOp::Sub),
            6 | 7 => Some(AOp::Div),
            _ => None,
        }
    };
    if md != 3 {
        let memk = match op {
            0xd8 => Some(MK::F32),
            0xdc => Some(MK::F64),
            0xda => Some(MK::I32),
            0xde => Some(MK::I16),
            _ => None,
        };
        if let Some(kind) = memk {
            if matches!(reg, 0 | 1 | 4 | 5 | 6 | 7) {
                if reg == 5 || reg == 7 {
                    let o = if reg == 5 { AOp::Sub } else { AOp::Div };
                    return x(XOp::Arith { dst: 0, a: Src::M(kind), b: Src::St(0), o }, 1, 0);
                }
                return x(XOp::Arith { dst: 0, a: Src::St(0), b: Src::M(kind), o: arith(reg).unwrap() }, 1, 0);
            }
            return x(XOp::Cmp { src: Src::M(kind), flags: false }, 1, if reg == 3 { -1 } else { 0 });
        }
        return match (op, reg) {
            (0xd9, 0) => x(XOp::LdM(MK::F32), 0, 1),
            (0xd9, 2) => x(XOp::StM(MK::F32), 1, 0),
            (0xd9, 3) => x(XOp::StM(MK::F32), 1, -1),
            (0xd9, 5) => x(XOp::Fldcw, 0, 0),
            (0xd9, 7) => x(XOp::Fnstcw, 0, 0),
            (0xdd, 0) => x(XOp::LdM(MK::F64), 0, 1),
            (0xdd, 1) => x(XOp::StM(MK::I64T), 1, -1),
            (0xdd, 2) => x(XOp::StM(MK::F64), 1, 0),
            (0xdd, 3) => x(XOp::StM(MK::F64), 1, -1),
            (0xdd, 7) => x(XOp::FnstswM, 0, 0),
            (0xdb, 0) => x(XOp::LdM(MK::I32), 0, 1),
            (0xdb, 5) => x(XOp::LdM(MK::F80), 0, 1),
            (0xdb, 7) => x(XOp::StM(MK::F80), 1, -1),
            (0xdb, 1) => x(XOp::StM(MK::I32T), 1, -1),
            (0xdb, 2) => x(XOp::StM(MK::I32), 1, 0),
            (0xdb, 3) => x(XOp::StM(MK::I32), 1, -1),
            (0xdf, 0) => x(XOp::LdM(MK::I16), 0, 1),
            (0xdf, 1) => x(XOp::StM(MK::I16T), 1, -1),
            (0xdf, 2) => x(XOp::StM(MK::I16), 1, 0),
            (0xdf, 3) => x(XOp::StM(MK::I16), 1, -1),
            (0xdf, 5) => x(XOp::LdM(MK::I64), 0, 1),
            (0xdf, 7) => x(XOp::StM(MK::I64), 1, -1),
            _ => badx(),
        };
    }
    let n = rm as i32 + 1;
    if op == 0xd8 {
        if matches!(reg, 0 | 1 | 4 | 5 | 6 | 7) {
            let (a, bb) = if reg != 5 && reg != 7 { (Src::St(0), Src::St(rm)) } else { (Src::St(rm), Src::St(0)) };
            return x(XOp::Arith { dst: 0, a, b: bb, o: arith(reg).unwrap() }, n, 0);
        }
        return x(XOp::Cmp { src: Src::St(rm), flags: false }, n, if reg == 3 { -1 } else { 0 });
    }
    if op == 0xdc {
        if matches!(reg, 0 | 1 | 4 | 5 | 6 | 7) {
            let (a, bb) = if reg == 4 || reg == 6 { (Src::St(0), Src::St(rm)) } else { (Src::St(rm), Src::St(0)) };
            return x(XOp::Arith { dst: rm, a, b: bb, o: arith(reg).unwrap() }, n, 0);
        }
        return x(XOp::Cmp { src: Src::St(rm), flags: false }, n, if reg == 3 { -1 } else { 0 });
    }
    if op == 0xde {
        if reg == 3 && rm == 1 {
            return x(XOp::Cmp { src: Src::St(1), flags: false }, 2, -2);
        }
        if matches!(reg, 0 | 1 | 4 | 5 | 6 | 7) {
            let (a, bb) = if reg == 4 || reg == 6 { (Src::St(0), Src::St(rm)) } else { (Src::St(rm), Src::St(0)) };
            return x(XOp::Arith { dst: rm, a, b: bb, o: arith(reg).unwrap() }, n.max(2), -1);
        }
        return badx();
    }
    if op == 0xd9 {
        return match (reg, rm) {
            (0, _) => x(XOp::LdSt(rm), n, 1),
            (1, _) => x(XOp::Fxch(rm), n, 0),
            (2, 0) => x(XOp::Nop, 0, 0),
            (4, 0) => x(XOp::Un(UOp::Neg), 1, 0),
            (4, 1) => x(XOp::Un(UOp::Abs), 1, 0),
            (4, 4) => x(XOp::Cmp { src: Src::Zero, flags: false }, 1, 0),
            (4, 5) => x(XOp::Fxam, 1, 0),
            (5, 0..=6) => {
                let v = match rm {
                    0 => 1.0,
                    1 => std::f64::consts::LOG2_10,
                    2 => std::f64::consts::LOG2_E,
                    3 => std::f64::consts::PI,
                    4 => std::f64::consts::LOG10_2,
                    5 => std::f64::consts::LN_2,
                    _ => 0.0,
                };
                x(XOp::LdC(v), 0, 1)
            }
            (7, 2) => x(XOp::Un(UOp::Sqrt), 1, 0),
            (7, 3) => x(XOp::Fsincos, 1, 1),
            (7, 4) => x(XOp::Un(UOp::Rnd), 1, 0),
            (7, 6) => x(XOp::Math1(M_SIN), 1, 0),
            (7, 7) => x(XOp::Math1(M_COS), 1, 0),
            (6, 0) => x(XOp::Math1(M_EXP2M1), 1, 0),
            (6, 2) => x(XOp::Fptan, 1, 1),
            (6, 3) => x(XOp::Fpatan, 2, -1),
            (6, 1) => x(XOp::Fyl2x, 2, -1),
            _ => badx(),
        };
    }
    if (op == 0xda || op == 0xdb) && reg <= 3 {
        let cc = match (op, reg) {
            (0xda, 0) => CC_B,
            (0xda, 1) => CC_E,
            (0xda, 2) => CC_BE,
            (0xda, 3) => CC_P,
            (0xdb, 0) => CC_AE,
            (0xdb, 1) => CC_NE,
            (0xdb, 2) => CC_A,
            _ => CC_NP,
        };
        return x(XOp::Fcmov { k: rm, cc }, n, 0);
    }
    if op == 0xda && reg == 5 && rm == 1 {
        return x(XOp::Cmp { src: Src::St(1), flags: false }, 2, -2);
    }
    if op == 0xdb && reg == 4 && rm == 2 {
        return x(XOp::Fnclex, 0, 0);
    }
    if op == 0xdb && (reg == 5 || reg == 6) {
        return x(XOp::Cmp { src: Src::St(rm), flags: true }, n, 0);
    }
    if op == 0xdd {
        return match reg {
            2 => x(XOp::StSt(rm), n.max(1), 0),
            3 => x(XOp::StSt(rm), n.max(1), -1),
            4 | 5 => x(XOp::Cmp { src: Src::St(rm), flags: false }, n, if reg == 5 { -1 } else { 0 }),
            _ => badx(),
        };
    }
    if op == 0xdf {
        if reg == 4 && rm == 0 {
            return x(XOp::FnstswAx, 0, 0);
        }
        if reg == 5 || reg == 6 {
            return x(XOp::Cmp { src: Src::St(rm), flags: true }, n, -1);
        }
    }
    badx()
}

// Under precision control 0x27f x87 rounds to 53 significant bits but still
// keeps the extended exponent. In particular, a nonzero product stored as
// double may be zero in memory and still be a nonzero divisor on the stack.
use crate::fc::{FnCompiler, L_FN, L_FT0, L_FT1, L_FZ, L_T0, L_T1};
use crate::wasm::*;
use iced_x86::Mnemonic;
use rustc_hash::FxHashMap;

// Two f64 locals per live product, allocated only for products reaching FDIV.
const PAIRS: u32 = crate::sse::L_DR + 1;
/// Backup f64 locals for x87_run straight-line NaN-check batching (cold replay on NaN).
pub const X87_BAK: u32 = PAIRS + 16;
// Virtual local indices above 127 use a 1-byte placeholder patched in-place by finalize_locals (physical count < 128).
pub const X87_INPUT: u32 = X87_BAK + 8;
pub const X87_END: usize = 144;
/// Runtime dirty bitmask for conditionally-written promoted scalar-f32 XMM registers (I32).
pub const L_XDIRTY: u32 = 144;
/// Extra virtual locals for sound [ESP+k] stack-slot promotion / value forwarding.
pub const L_STK_I32: u32 = 145;
pub const N_STK_I32: u32 = 16;
pub const L_STK_F32: u32 = L_STK_I32 + N_STK_I32; // 161..177
pub const N_STK_F32: u32 = 16;
pub const L_STK_F64: u32 = L_STK_F32 + N_STK_F32; // 177..193
pub const N_STK_F64: u32 = 16;
pub const LOCAL_END: usize = (L_STK_F64 + N_STK_F64) as usize;

#[derive(Clone, Copy)]
pub enum Batch {
    Single,
    Capture(u32),
    Replay(u32),
    FinalNan(u32),
}

#[derive(Clone, Copy, PartialEq)]
pub enum Ze {
    Never,
    TestDenominator,
    Both,
}

// A caller can read sticky exceptions after return. Only a proven clear
// or known operands can remove the update. LdC always pushes ST(0).
fn ze_policy(a: Src, b: Src, prev: Option<XOp>, next: Option<XOp>) -> Ze {
    if matches!(next, Some(XOp::Fnclex)) || a == b {
        return Ze::Never;
    }
    if let Some(XOp::LdC(v)) = prev {
        if (b == Src::St(0) && v != 0.0) || (a == Src::St(0) && v == 0.0) {
            return Ze::Never;
        }
        if a == Src::St(0) && v.is_finite() {
            return Ze::TestDenominator;
        }
    }
    Ze::Both
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ze_survives_return_and_unknown_inputs() {
        let (a, b) = (Src::St(0), Src::St(1));
        assert!(ze_policy(a, b, None, None) == Ze::Both);
        assert!(ze_policy(a, b, Some(XOp::LdC(1.0)), None) == Ze::TestDenominator);
        assert!(ze_policy(b, a, Some(XOp::LdC(0.0)), None) == Ze::Both);
    }

    #[test]
    fn ze_is_dead_only_with_a_proof() {
        let (a, b) = (Src::St(0), Src::St(1));
        assert!(ze_policy(a, b, None, Some(XOp::Fnclex)) == Ze::Never);
        assert!(ze_policy(a, a, None, None) == Ze::Never);
        assert!(ze_policy(a, b, Some(XOp::LdC(0.0)), None) == Ze::Never);
        assert!(ze_policy(b, a, Some(XOp::LdC(1.0)), None) == Ze::Never);
    }
}

#[derive(Default)]
pub struct Products {
    pub save: FxHashMap<u32, u32>,
    pub ze: FxHashMap<u32, Ze>,
    pub divide: FxHashMap<u32, [Option<u32>; 2]>,
}

impl FnCompiler {
    pub fn products(&self, insns: &[std::rc::Rc<Ins>]) -> Products {
        let mut plan = Products::default();
        if self.x87s.is_empty() {
            return plan;
        }
        let track_products = insns.iter().any(|i| matches!(i.mn, Mnemonic::Fdiv | Mnemonic::Fdivp | Mnemonic::Fdivr | Mnemonic::Fdivrp));
        if !track_products && !insns.iter().any(|i| matches!(i.mn, Mnemonic::Fidiv | Mnemonic::Fidivr)) {
            return plan;
        }
        let op_at = |n: usize| self.x87s.get(&insns.get(n)?.address).map(|x| x.op);
        // Provenance ends at block boundaries, calls and arithmetic that
        // changes the value. FXCH and register copies preserve it.
        let mut slots: [Option<(u32, u32)>; 8] = [None; 8];
        let mut const_val: [Option<f64>; 8] = [None; 8];
        // f32/i32/small-const factors have exponents in [-150, +150]; their product lies in [-300, +300],
        // >700 orders of magnitude inside IEEE-754 f64 normal range [-1022, +1024], so it can never
        // underflow/overflow f64 and never needs extended-exponent prepare_division/finish_division.
        let mut f32_safe: [bool; 8] = [false; 8];
        for (index, i) in insns.iter().enumerate() {
            if i.mn == Mnemonic::Call {
                slots.fill(None);
                const_val.fill(None);
                f32_safe.fill(false);
            }
            let Some(xs) = self.x87s.get(&i.address) else { continue };
            let Some(&depth) = self.depth_at.get(&i.address) else { break };
            let d = depth as usize;
            if depth < xs.need || depth + xs.delta > 8 || d > 8 {
                break;
            }
            match xs.op {
                XOp::LdSt(k) => {
                    let src = d - 1 - k as usize;
                    slots[d] = slots[src];
                    const_val[d] = const_val[src];
                    f32_safe[d] = f32_safe[src];
                }
                XOp::LdC(v) => {
                    slots[d] = None;
                    const_val[d] = Some(v);
                    f32_safe[d] = v == 0.0 || (v.abs() >= 1e-30 && v.abs() <= 1e30);
                }
                XOp::LdM(mk) => {
                    slots[d] = None;
                    const_val[d] = None;
                    f32_safe[d] = matches!(mk, MK::F32 | MK::I16 | MK::I32);
                }
                XOp::StSt(k) => {
                    let dst = d - 1 - k as usize;
                    slots[dst] = slots[d - 1];
                    const_val[dst] = const_val[d - 1];
                    f32_safe[dst] = f32_safe[d - 1];
                }
                XOp::Fxch(k) => {
                    let oth = d - 1 - k as usize;
                    slots.swap(d - 1, oth);
                    const_val.swap(d - 1, oth);
                    f32_safe.swap(d - 1, oth);
                }
                XOp::Arith { dst, a, b, o } => {
                    let src_const = |s: Src| -> Option<f64> {
                        match s {
                            Src::Zero => Some(0.0),
                            Src::St(k) => const_val[d - 1 - k as usize],
                            Src::M(_) => None,
                        }
                    };
                    let src_safe = |s: Src| -> bool {
                        match s {
                            Src::Zero => true,
                            Src::St(k) => f32_safe[d - 1 - k as usize],
                            Src::M(mk) => matches!(mk, MK::F32 | MK::I16 | MK::I32),
                        }
                    };
                    if o == AOp::Div {
                        let prev = index.checked_sub(1).and_then(op_at);
                        let mut ze = ze_policy(a, b, prev, op_at(index + 1));
                        if ze != Ze::Never {
                            let ca = src_const(a);
                            let cb = src_const(b);
                            if cb.is_some_and(|v| v != 0.0) || ca == Some(0.0) {
                                ze = Ze::Never;
                            } else if ze == Ze::Both && ca.is_some_and(|v| v.is_finite() && v != 0.0) {
                                ze = Ze::TestDenominator;
                            }
                        }
                        if ze != Ze::Both {
                            plan.ze.insert(i.address, ze);
                        }
                        let sources = [a, b].map(|s| {
                            let Src::St(k) = s else { return None };
                            let (va, loc) = slots[d - 1 - k as usize]?;
                            plan.save.insert(va, loc);
                            Some(loc)
                        });
                        if sources != [None, None] {
                            plan.divide.insert(i.address, sources);
                        }
                    }
                    let target = d - 1 - dst as usize;
                    slots[target] = None;
                    if track_products && o == AOp::Mul && !(src_safe(a) && src_safe(b)) {
                        let pair = (0..8)
                            .map(|j| PAIRS + j * 2)
                            .find(|p| !slots[..d].iter().flatten().any(|(_, loc)| loc == p))
                            .unwrap();
                        slots[target] = Some((i.address, pair));
                    }
                    const_val[target] = None;
                    f32_safe[target] = false;
                }
                XOp::Un(u) => {
                    slots[d - 1] = None;
                    match u {
                        UOp::Neg => const_val[d - 1] = const_val[d - 1].map(|v| -v),
                        UOp::Abs => const_val[d - 1] = const_val[d - 1].map(|v| v.abs()),
                        UOp::Sqrt | UOp::Rnd => {
                            const_val[d - 1] = None;
                            f32_safe[d - 1] = false;
                        }
                    }
                }
                XOp::Math1(_) | XOp::Fcmov { .. } => {
                    slots[d - 1] = None;
                    const_val[d - 1] = None;
                    f32_safe[d - 1] = false;
                }
                XOp::Fsincos | XOp::Fptan => {
                    slots[d - 1..=d].fill(None);
                    const_val[d - 1..=d].fill(None);
                    f32_safe[d - 1..=d].fill(false);
                }
                XOp::Fpatan | XOp::Fyl2x => {
                    slots[d - 2] = None;
                    const_val[d - 2] = None;
                    f32_safe[d - 2] = false;
                }
                _ => {}
            }
        }
        plan
    }
}

// Split a finite nonzero factor as m*2^e with 1 <= |m| < 2. Accumulate
// numerator exponents positively and denominator exponents negatively.
// Zeros, infinities and NaNs keep their ordinary division semantics.
fn factor(c: &mut Code, local: u32, sign: u8) {
    c.get(local);
    c.set(L_FZ);
    c.get(local);
    c.op(F64_ABS);
    c.f64(0.0);
    c.op(F64_GT);
    c.get(local);
    c.op(F64_ABS);
    c.f64(f64::INFINITY);
    c.ops(&[F64_LT, AND, IF, 0x40]);
    c.get(local);
    c.op(F64_ABS);
    c.f64(f64::MIN_POSITIVE);
    c.ops(&[F64_LT, IF, 0x40]);
    c.get(local);
    c.f64((1u64 << 54) as f64);
    c.op(F64_MUL);
    c.set(L_FZ);
    c.get(L_T0);
    c.i32(-54);
    c.op(sign);
    c.set(L_T0);
    c.op(END);
    c.get(L_FZ);
    c.op(0xbd);
    c.i64(52);
    c.ops(&[I64_SHR_U, WRAP]);
    c.i32(2047);
    c.op(AND);
    c.i32(1023);
    c.op(SUB);
    c.set(L_T1);
    c.get(L_T0);
    c.get(L_T1);
    c.op(sign);
    c.set(L_T0);
    c.get(L_FZ);
    c.op(0xbd);
    c.get(L_T1);
    c.op(X64S);
    c.i64(52);
    c.ops(&[I64_SHL, 0x7d, 0xbf]); // subtract exponent, reinterpret as f64
    c.set(L_FZ);
    c.op(END);
    c.get(L_FZ);
}

pub fn prepare_division(c: &mut Code, products: [Option<u32>; 2], hint: bool) {
    c.i32(0);
    c.set(L_T0);
    let mut first = true;
    for (local, pair) in [L_FT0, L_FT1].into_iter().zip(products) {
        if pair.is_some() {
            // Biased exponent 0 or 2047. Normal products stay on the hot path.
            c.get(local);
            c.op(0xbd);
            c.i64(52);
            c.ops(&[I64_SHR_U, WRAP]);
            c.i32(2047);
            c.op(AND);
            c.i32(1);
            c.op(SUB);
            c.i32(2046);
            c.op(GE_U);
            if !first { c.op(OR); }
            first = false;
        }
    }
    if hint { c.hint(0); }
    c.ops(&[IF, 0x40]);
    for ((local, sign), pair) in [(L_FT0, ADD), (L_FT1, SUB)].into_iter().zip(products) {
        if let Some(p) = pair {
            factor(c, p, sign);
            factor(c, p + 1, sign);
            c.op(F64_MUL);
        } else {
            factor(c, local, sign);
        }
        c.set(local);
    }
    c.op(END);
    c.get(L_FT0);
    c.get(L_FT1);
}

pub fn finish_division(c: &mut Code, hint: bool) {
    c.set(L_FN);
    c.get(L_T0);
    if hint { c.hint(0); }
    c.ops(&[IF, 0x40, LOOP, 0x40]);
    // Apply the net power only after cancellation. Steps of 512 keep
    // intermediate products normal until the last representable step.
    c.i32(512);
    c.i32(-512);
    c.get(L_T0);
    c.get(L_T0);
    c.i32(-512);
    c.ops(&[LT_S, SELECT]);
    c.get(L_T0);
    c.i32(512);
    c.ops(&[GT_S, SELECT]);
    c.set(L_T1);
    c.get(L_FN);
    c.get(L_T1);
    c.i32(1023);
    c.ops(&[ADD, X64U]);
    c.i64(52);
    c.ops(&[I64_SHL, 0xbf, F64_MUL]);
    c.set(L_FN);
    c.get(L_T0);
    c.get(L_T1);
    c.op(SUB);
    c.tee(L_T0);
    c.ops(&[BR_IF, 0, END, END]);
    c.get(L_FN);
}
