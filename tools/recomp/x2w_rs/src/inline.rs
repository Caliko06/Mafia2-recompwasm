//! `--inline` / `--intrinsics`: snippets spliced at direct call sites.
//!
//! A snippet is position-independent wasm for a leaf callee body in virtual locals. It starts with local 4 = guest ESP
//! at callee entry ([esp] = return address, already written by the caller) and leaves ESP unchanged; the call site does
//! the `ret imm` adjustment (and the return-address check when the callee writes memory). Inlined code shares the
//! caller's GPR locals, exactly like the x86 it replaces.
//!
//! Intrinsics replace verified MSVC CRT bodies with wasm bulk-memory / SIMD128. They keep cdecl's contract (EAX, ESP,
//! EBX/EBP/ESI/EDI, memory); ECX, EDX and EFLAGS are volatile and left as they were instead of as the CRT leaves them.
use crate::fc::*;
use crate::front::*;
use crate::sse::is_sse;
use crate::wasm::*;
use crate::x87::{x87_sem, XOp, MK};
use iced_x86::{FlowControl, Mnemonic as M};
use rustc_hash::{FxHashMap, FxHashSet};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Intr {
    Memcpy,
    Memset,
    Strlen,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MathIntr {
    /// MSVC `_CIsqrt`: ST(0) -> ST(0), cdecl ret 0, preserves all GPRs
    Cisqrt,
    /// MSVC `_CIcos` / `_CIsin`: ST(0) -> ST(0), cdecl ret 0
    Cicos,
    Cisin,
    /// MSVC `_CIatan2`: ST(1)=y, ST(0)=x -> pops to ST(0)=atan2(y, x)
    Ciatan2,
    /// MSVC `_CIfmod`: ST(1)=x, ST(0)=y -> pops to ST(0)=fmod(x, y) + 0.0
    Cifmod,
    /// MSVC `_ftol2_sse`: pops ST(0) -> EAX (truncating i32), gated by [sse2_flag_va] != 0
    Ftol2Sse(u32),
    /// MSVC `_ftol2`: pops ST(0) -> EDX:EAX (truncating signed i64)
    Ftol2,
    /// MSVC `floor(double)` / `ceil(double)`: cdecl(f64 at [esp+0]) -> pushes ST(0)
    Floor,
    Ceil,
}

/// (VA, intrinsic, first 24 bytes of the function): VAs verified with objdump/Capstone against GOG mafia2.exe,
/// PhysXCore.dll, PhysXLoader.dll, NxCooking.dll and all 6 APEX DLLs (memcpy and memmove share one overlap-safe body).
/// The byte prefix rejects any other build.
const CRT: &[(u32, Intr, &str)] = &[
    // mafia2.exe
    (0x00e73200, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x00e75b50, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x00e72ba0, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x00e7e9c0, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // PhysXCore.dll
    (0x101e19c0, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x101e1ea0, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x101e1e20, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x101ef8e0, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // PhysXLoader.dll
    (0x104073f0, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10408f70, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10405970, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x10405680, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // NxCooking.dll
    (0x10530350, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x105306c0, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x105302d0, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x1053b3e0, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // APEX_release.dll
    (0x1062ee00, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10633b30, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10633250, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x10638820, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // APEX_Clothing.dll
    (0x10731e20, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10737180, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10732190, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x10733bf0, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // APEX_Destructible.dll
    (0x1084aa10, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10858670, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x1084ad80, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x10855600, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // APEX_Emitter.dll
    (0x1092e090, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x1093a6e0, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x1092e400, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x10937f80, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // APEX_IOFX.dll
    (0x10a29710, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10a35fc0, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10a29a80, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x10a33790, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
    // APEX_Particles.dll
    (0x10b15d40, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10b16340, Intr::Memcpy, "558bec57568b750c8b4d108b7d088bc18bd103c63bfe7608"),
    (0x10b15cc0, Intr::Memset, "8b54240c8b4c240485d2746933c08a44240884c0751681fa"),
    (0x10b1fe00, Intr::Strlen, "8b4c2404f7c10300000074248a0183c10184c0744ef7c103"),
];

const MATH_CRT: &[(u32, MathIntr, &str)] = &[
    (0x00e72c20, MathIntr::Cisqrt, "83ec0cdd1424e86d220100e80d00000083c40cc38d542404"),
    (0x00e72d20, MathIntr::Cicos, "833de414cd0100743283ec080fae5c24048b44240425801f"),
    (0x00e730d0, MathIntr::Cisin, "833de414cd0100743283ec080fae5c24048b44240425801f"),
    (0x00e7303a, MathIntr::Ciatan2, "baa00eab01e9fc340100ccccccccccccccccccccccccba50"),
    (0x00e7305a, MathIntr::Cifmod, "ba5001ab01e9dc340100d9c9833d3cc7cc01017404d9f8eb"),
    (0x00e74a00, MathIntr::Ftol2Sse(0x01cd14e8), "833de814cd0100742d558bec83ec0883e4f8dd1c24f20f2c"),
    (0x00e74a36, MathIntr::Ftol2, "558bec83ec2083e4f0d9c0d9542418df7c2410df6c24108b"),
    (0x101e1d30, MathIntr::Ftol2Sse(0x102db500), "833d00b52d1000742d558bec83ec0883e4f8dd1c24f20f2c"),
    (0x10530d70, MathIntr::Ftol2Sse(0x10557020), "833d2070551000742d558bec83ec0883e4f8dd1c24f20f2c"),
    (0x00e72870, MathIntr::Floor, "833de414cd01000f849e21010083ec080fae5c24048b4424"),
    (0x00e72750, MathIntr::Ceil, "833de414cd01000f84e921010083ec080fae5c24048b4424"),
    (0x101e1600, MathIntr::Floor, "833dfcb42d10000f840d5a000083ec080fae5c24048b4424"),
    (0x101e23d0, MathIntr::Ceil, "833dfcb42d10000f849768000083ec080fae5c24048b4424"),
    (0x10b15630, MathIntr::Cisqrt, "83ec0cdd1424e8cd440000e80d00000083c40cc38d542404"),
    (0x10a29cf0, MathIntr::Cisqrt, "83ec0cdd1424e8cd3e0000e80d00000083c40cc38d542404"),
    (0x1092eb40, MathIntr::Cisqrt, "83ec0cdd1424e84d4b0000e80d00000083c40cc38d542404"),
    (0x1084b080, MathIntr::Cisqrt, "83ec0cdd1424e82d5b0000e80d00000083c40cc38d542404"),
    (0x1092ec00, MathIntr::Ftol2Sse(0x10988738), "833d3887981000742d558bec83ec0883e4f8dd1c24f20f2c"),
];

pub fn intrinsics_of(im: &Image, entries: &[u32]) -> FxHashMap<u32, Intr> {
    let es: FxHashSet<u32> = entries.iter().copied().collect();
    CRT.iter()
        .filter(|&&(va, _, sig)| {
            if !es.contains(&va) || !im.in_image(va as i64) || !im.in_image(va as i64 + 23) {
                return false;
            }
            (0..24).all(|k| im.u8(va as i64 + k) == u8::from_str_radix(&sig[2 * k as usize..2 * k as usize + 2], 16).unwrap())
        })
        .map(|&(va, k, _)| (va, k))
        .collect()
}

pub fn math_intrinsics_of(im: &Image, entries: &[u32]) -> FxHashMap<u32, MathIntr> {
    let es: FxHashSet<u32> = entries.iter().copied().collect();
    MATH_CRT
        .iter()
        .filter(|&&(va, _, sig)| {
            if !es.contains(&va) || !im.in_image(va as i64) || !im.in_image(va as i64 + 23) {
                return false;
            }
            (0..24).all(|k| im.u8(va as i64 + k) == u8::from_str_radix(&sig[2 * k as usize..2 * k as usize + 2], 16).unwrap())
        })
        .map(|&(va, k, _)| (va, k))
        .collect()
}

pub struct Snippet {
    pub b: Vec<u8>,
    pub local_ops: Vec<(usize, u32)>,
    pub hints: Vec<(usize, u8)>,
    pub rel: Vec<Rel>,
    pub imm: i64,
    pub check_ret: bool,
    pub reads_ret: bool,
    pub uses_esp: bool,
    pub xmm_rd: u8,
    pub xmm_wr: u8,
    pub x87_max: i32,
    pub x87_nout: i32,
    pub x87_depth0_only: bool,
}

impl Snippet {
    pub fn from_code(
        c: Code,
        imm: i64,
        check_ret: bool,
        reads_ret: bool,
        uses_esp: bool,
        xmm_rd: u8,
        xmm_wr: u8,
        x87_depth0_only: bool,
        x87_nout: i32,
    ) -> Snippet {
        let x87_max = c
            .local_ops
            .iter()
            .filter_map(|&(_, k)| if k >= L_S && k < L_S + 8 { Some((k - L_S + 1) as i32) } else { None })
            .max()
            .unwrap_or(0);
        Snippet {
            b: c.b,
            local_ops: c.local_ops,
            hints: c.hints,
            rel: c.rel.unwrap_or_default(),
            imm,
            check_ret,
            reads_ret,
            uses_esp,
            xmm_rd,
            xmm_wr,
            x87_max,
            x87_nout,
            x87_depth0_only,
        }
    }
    pub fn splice_shifted(&self, c: &mut Code, x87_shift: u32) {
        let base = c.b.len();
        c.b.extend_from_slice(&self.b);
        c.local_ops.extend(self.local_ops.iter().map(|&(o, k)| {
            let k2 = if x87_shift != 0 && k >= L_S && k < L_S + 8 { k + x87_shift } else { k };
            (o + base, k2)
        }));
        c.hints.extend(self.hints.iter().map(|&(o, v)| (o + base, v)));
        if let Some(r) = c.rel.as_mut() {
            r.extend(self.rel.iter().map(|x| Rel { off: x.off + base, ..*x }));
        }
    }
}

const V128_LOAD: u8 = 0x00;
const V128_STORE: u8 = 0x0b;
const I8X16_SPLAT: u8 = 0x0f;
const I8X16_EQ: u8 = 0x23;
const I8X16_BITMASK: u8 = 0x64;

fn simd(c: &mut Code, op: u8) {
    c.ops(&[0xfd, op]);
}

fn vld(c: &mut Code, off: u32) {
    simd(c, V128_LOAD);
    c.memarg(0, off);
}

fn vst(c: &mut Code, off: u32) {
    simd(c, V128_STORE);
    c.memarg(0, off);
}

/// push arg k (0-based) of a cdecl frame
fn arg(c: &mut Code, k: u32) {
    c.get(4);
    c.load(32, Some(c.g + 4 + 4 * k), false);
}

/// trap if the pointer on top of the stack (also in `l`) lies outside guest memory (address + G would wrap)
fn guard(c: &mut Code, l: u32) {
    let gsize = crate::fc::gsize(c.g);
    c.get(l);
    c.i32(gsize);
    c.op(GE_U);
    c.hint(0);
    c.ops(&[IF, 0x40, UNREACHABLE, END]);
}

/// The intrinsic's body: reads its cdecl args from [esp+4..], leaves the result in EAX (local 0).
pub fn emit_intrinsic(c: &mut Code, k: Intr) {
    let g = c.g as i64;
    let (a, b, n) = (L_T0, L_T1, L_T2);
    match k {
        Intr::Memcpy | Intr::Memset => {
            let g0 = c.g;
            let lim = crate::fc::gsize(g0) - 64;
            let t = L_RT;
            let (v0, v1, v2, v3) = (crate::sse::L_VA, crate::sse::L_VB, crate::sse::L_VR, crate::sse::L_OLD);
            arg(c, 0);
            c.set(a);
            arg(c, 1);
            c.set(b);
            arg(c, 2);
            c.tee(n);
            c.ops(&[IF, 0x40]);
            guard(c, a);
            if k == Intr::Memcpy {
                guard(c, b);
            }
            // Fast path for 1..=64 bytes when strictly within [0, gsize-64] (no 32-bit wrap, overlap-safe).
            // Falls through to memory.copy / memory.fill for >64B or near-end-of-guest-memory boundary traps.
            c.get(n);
            c.i32(64);
            c.op(LE_U);
            c.get(a);
            c.i32(lim);
            c.ops(&[LE_U, AND]);
            if k == Intr::Memcpy {
                c.get(b);
                c.i32(lim);
                c.ops(&[LE_U, AND]);
            }
            c.hint(1);
            c.ops(&[IF, 0x40]);
            if k == Intr::Memcpy {
                // 16..=64B vs 1..=15B
                c.get(n);
                c.i32(16);
                c.op(GE_U);
                c.ops(&[IF, 0x40]);
                // 16..=32B: 2 overlapping v128 loads then 2 stores (100% overlap-safe)
                c.get(n);
                c.i32(32);
                c.op(LE_U);
                c.ops(&[IF, 0x40]);
                c.get(b);
                vld(c, g0);
                c.set(v0);
                c.get(b);
                c.get(n);
                c.op(ADD);
                c.i32(16);
                c.op(SUB);
                vld(c, g0);
                c.set(v1);
                c.get(a);
                c.get(v0);
                vst(c, g0);
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(16);
                c.op(SUB);
                c.get(v1);
                vst(c, g0);
                c.op(ELSE);
                // 33..=64B: 4 overlapping v128 loads then 4 stores (100% overlap-safe)
                c.get(b);
                vld(c, g0);
                c.set(v0);
                c.get(b);
                vld(c, g0 + 16);
                c.set(v1);
                c.get(b);
                c.get(n);
                c.op(ADD);
                c.i32(32);
                c.op(SUB);
                c.tee(t);
                vld(c, g0);
                c.set(v2);
                c.get(t);
                vld(c, g0 + 16);
                c.set(v3);
                c.get(a);
                c.get(v0);
                vst(c, g0);
                c.get(a);
                c.get(v1);
                vst(c, g0 + 16);
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(32);
                c.op(SUB);
                c.tee(t);
                c.get(v2);
                vst(c, g0);
                c.get(t);
                c.get(v3);
                vst(c, g0 + 16);
                c.op(END);
                c.op(ELSE);
                // 1..=15B
                c.get(n);
                c.i32(8);
                c.op(GE_U);
                c.ops(&[IF, 0x40]);
                // 8..=15B: 2 overlapping i64 loads then 2 stores
                c.get(b);
                c.gmem_off(I64_LOAD, g0);
                c.set(L_Q0);
                c.get(b);
                c.get(n);
                c.op(ADD);
                c.i32(8);
                c.op(SUB);
                c.gmem_off(I64_LOAD, g0);
                c.set(L_Q1);
                c.get(a);
                c.get(L_Q0);
                c.gmem_off(I64_STORE, g0);
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(8);
                c.op(SUB);
                c.get(L_Q1);
                c.gmem_off(I64_STORE, g0);
                c.op(ELSE);
                c.get(n);
                c.i32(4);
                c.op(GE_U);
                c.ops(&[IF, 0x40]);
                // 4..=7B: 2 overlapping i32 loads then 2 stores
                c.get(b);
                c.load(32, Some(g0), false);
                c.set(t);
                c.get(b);
                c.get(n);
                c.op(ADD);
                c.i32(4);
                c.op(SUB);
                c.load(32, Some(g0), false);
                c.set(L_EA);
                c.get(a);
                c.get(t);
                c.store(32, Some(g0));
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(4);
                c.op(SUB);
                c.get(L_EA);
                c.store(32, Some(g0));
                c.op(ELSE);
                // 1..=3B: load 3 overlapping bytes (0, n>>1, n-1) before any store
                c.get(b);
                c.load(8, Some(g0), false);
                c.set(t);
                c.get(b);
                c.get(n);
                c.i32(1);
                c.ops(&[SHR_U, ADD]);
                c.load(8, Some(g0), false);
                c.set(L_EA);
                c.get(b);
                c.get(n);
                c.op(ADD);
                c.i32(1);
                c.op(SUB);
                c.load(8, Some(g0), false);
                c.set(L_TV);
                c.get(a);
                c.get(t);
                c.store(8, Some(g0));
                c.get(a);
                c.get(n);
                c.i32(1);
                c.ops(&[SHR_U, ADD]);
                c.get(L_EA);
                c.store(8, Some(g0));
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(1);
                c.op(SUB);
                c.get(L_TV);
                c.store(8, Some(g0));
                c.op(END);
                c.op(END);
                c.op(END);
            } else {
                // Memset 1..=64B
                c.get(n);
                c.i32(16);
                c.op(GE_U);
                c.ops(&[IF, 0x40]);
                c.get(b);
                simd(c, I8X16_SPLAT);
                c.set(v0);
                c.get(n);
                c.i32(32);
                c.op(LE_U);
                c.ops(&[IF, 0x40]);
                c.get(a);
                c.get(v0);
                vst(c, g0);
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(16);
                c.op(SUB);
                c.get(v0);
                vst(c, g0);
                c.op(ELSE);
                c.get(a);
                c.get(v0);
                vst(c, g0);
                c.get(a);
                c.get(v0);
                vst(c, g0 + 16);
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(32);
                c.op(SUB);
                c.tee(t);
                c.get(v0);
                vst(c, g0);
                c.get(t);
                c.get(v0);
                vst(c, g0 + 16);
                c.op(END);
                c.op(ELSE);
                c.get(n);
                c.i32(8);
                c.op(GE_U);
                c.ops(&[IF, 0x40]);
                c.get(b);
                c.i32(0xff);
                c.ops(&[AND, X64U]);
                c.i64(0x0101_0101_0101_0101u64 as i64);
                c.op(I64_MUL);
                c.set(L_Q0);
                c.get(a);
                c.get(L_Q0);
                c.gmem_off(I64_STORE, g0);
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(8);
                c.op(SUB);
                c.get(L_Q0);
                c.gmem_off(I64_STORE, g0);
                c.op(ELSE);
                c.get(n);
                c.i32(4);
                c.op(GE_U);
                c.ops(&[IF, 0x40]);
                c.get(b);
                c.i32(0xff);
                c.op(AND);
                c.i32(0x0101_0101);
                c.op(MUL);
                c.set(t);
                c.get(a);
                c.get(t);
                c.store(32, Some(g0));
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(4);
                c.op(SUB);
                c.get(t);
                c.store(32, Some(g0));
                c.op(ELSE);
                c.get(a);
                c.get(b);
                c.store(8, Some(g0));
                c.get(a);
                c.get(n);
                c.i32(1);
                c.ops(&[SHR_U, ADD]);
                c.get(b);
                c.store(8, Some(g0));
                c.get(a);
                c.get(n);
                c.op(ADD);
                c.i32(1);
                c.op(SUB);
                c.get(b);
                c.store(8, Some(g0));
                c.op(END);
                c.op(END);
                c.op(END);
            }
            c.op(ELSE);
            c.get(a);
            c.i32(g);
            c.op(ADD);
            c.get(b);
            if k == Intr::Memcpy {
                c.i32(g);
                c.op(ADD);
                c.get(n);
                c.ops(&[0xfc, 0x0a, 0x00, 0x00]); // memory.copy (overlap-safe, as the CRT's backward path)
            } else {
                c.get(n);
                c.ops(&[0xfc, 0x0b, 0x00]); // memory.fill (low byte of the value)
            }
            c.op(END);
            c.op(END);
            c.get(a);
            c.set(0);
        }
        Intr::Strlen => {
            arg(c, 0);
            c.set(a);
            guard(c, a);
            // first aligned 16-byte block, matches before the string start shifted out
            c.get(a);
            c.i32(!15i64);
            c.op(AND);
            c.tee(b);
            simd(c, V128_LOAD);
            c.memarg(4, c.g);
            c.i32(0);
            simd(c, I8X16_SPLAT);
            simd(c, I8X16_EQ);
            simd(c, I8X16_BITMASK);
            c.get(a);
            c.i32(15);
            c.op(AND);
            c.op(SHR_U);
            c.tee(n);
            c.ops(&[IF, 0x40]);
            c.get(n);
            c.op(CTZ);
            c.set(0);
            c.op(ELSE);
            c.ops(&[LOOP, 0x40]);
            c.get(b);
            c.i32(16);
            c.op(ADD);
            c.tee(b);
            simd(c, V128_LOAD);
            c.memarg(4, c.g);
            c.i32(0);
            simd(c, I8X16_SPLAT);
            simd(c, I8X16_EQ);
            simd(c, I8X16_BITMASK);
            c.tee(n);
            c.op(EQZ);
            c.br(0, true);
            c.op(END);
            c.get(b);
            c.get(n);
            c.op(CTZ);
            c.op(ADD);
            c.get(a);
            c.op(SUB);
            c.set(0);
            c.op(END);
        }
    }
}

pub fn intrinsic_snippet(k: Intr, g: u32, obj: bool) -> Snippet {
    let mut c = Code::new(g);
    if obj {
        c.rel = Some(vec![]);
    }
    emit_intrinsic(&mut c, k);
    let rw = matches!(k, Intr::Memcpy | Intr::Memset);
    Snippet::from_code(c, 0, rw, rw, true, 0, 0, false, 0)
}

/// Cheap rejection before analysis: a callee of at most `max` instructions (up to 44 for pure x87 math leaves)
/// with no calls, no branches out of itself, no indirect jumps, no string/fs/segment/trapping instructions,
/// and one `ret imm` value. SSE and pure (0,0)/(0,1) register x87 leaf helpers (Vec3/Mat34/AABB/PhysX) are allowed.
fn prefilter(im: &Image, e: u32, max: usize) -> Option<i64> {
    let mut seen: FxHashSet<u32> = FxHashSet::default();
    let mut todo = vec![e];
    let mut imm: Option<i64> = None;
    let mut has_x87 = false;
    let x87_cap = max.max(56);
    while let Some(mut a) = todo.pop() {
        loop {
            if !seen.insert(a) {
                break;
            }
            if seen.len() > x87_cap || !im.in_text(a) {
                return None;
            }
            let i = decode_at(&im.img, im.base, a)?;
            if i.far || i.is_string() {
                return None;
            }
            match x87_sem(&i) {
                Ok(None) => {}
                Ok(Some(xs)) => {
                    if matches!(
                        xs.op,
                        XOp::Fldcw
                            | XOp::Fnstcw
                            | XOp::FnstswM
                            | XOp::Fxam
                            | XOp::Math1(_)
                            | XOp::Fsincos
                            | XOp::Fptan
                            | XOp::Fpatan
                            | XOp::Fyl2x
                            | XOp::LdM(MK::F80)
                            | XOp::StM(MK::F80)
                    ) {
                        return None;
                    }
                    has_x87 = true;
                }
                Err(_) => return None,
            }
            if is_sse(&i) && (matches!(i.mn, M::Stmxcsr | M::Ldmxcsr) || crate::sse::check(&i).is_err()) {
                return None;
            }
            if i.ops.iter().any(|o| o.t == OT::Mem && !matches!(o.mem.seg, RNONE | 50 | 51)) {
                return None;
            }
            match i.mn {
                M::Call | M::Int3 | M::Int | M::Int1 | M::Into | M::Hlt | M::Ud2 | M::Iretd | M::Retf | M::Std | M::Cld | M::Pushfd | M::Popfd => return None,
                M::Ret => {
                    let v = i.ops.first().map(|o| o.imm).unwrap_or(0);
                    if imm.is_some() && imm != Some(v) {
                        return None;
                    }
                    imm = Some(v);
                    break;
                }
                _ => {}
            }
            if matches!(i.fc, FlowControl::UnconditionalBranch | FlowControl::ConditionalBranch | FlowControl::IndirectBranch)
                || matches!(i.mn, M::Loop | M::Loope | M::Loopne | M::Jecxz)
            {
                let op = i.ops.first()?;
                if op.t != OT::Imm {
                    return None;
                }
                let t = op.imm as u32;
                if t != e && im.is_func(t) {
                    return None;
                }
                todo.push(t);
                if i.mn == M::Jmp {
                    break;
                }
            }
            a = i.end();
        }
    }
    if !has_x87 && seen.len() > max {
        return None;
    }
    imm
}

fn leaf_snippet(cx: &mut Cx, e: u32, max: usize) -> Option<Snippet> {
    let imm = prefilter(cx.lf.im, e, max)?;
    let mut fc = analyze_fn(cx, e).ok()?;
    fc.analyze_gpr_abi(cx);
    let leaf = fc.rpo_list.iter().all(|&n| {
        let nd = &fc.nodes[n];
        nd.kind == NK::Code && matches!(nd.term, NT::Goto | NT::GotoCond | NT::Cond | NT::Ret)
    });
    if !leaf || fc.irreducible || fc.flags_in != 0 || !(fc.sig == (0, 0) || fc.sig == (0, 1)) || !fc.ret_esp_ok || !fc.foreign_targets.is_empty() {
        return None;
    }
    fc.emit_snippet(cx, imm).ok()
}

/// Snippets for every eligible entry: intrinsics (when `intr` is set) and, when `max > 0`, tiny leaf functions.
pub fn build_table(
    im: &Image,
    cfg: &ModCfg,
    entries: &[u32],
    intr: &FxHashMap<u32, Intr>,
    max: usize,
    nth: usize,
) -> Arc<FxHashMap<u32, Snippet>> {
    let mut table: FxHashMap<u32, Snippet> = intr.iter().map(|(&va, &k)| (va, intrinsic_snippet(k, cfg.g, cfg.obj))).collect();
    if max > 0 {
        let next = AtomicUsize::new(0);
        let out: Mutex<Vec<(u32, Snippet)>> = Mutex::new(vec![]);
        std::thread::scope(|s| {
            for _ in 0..nth.max(1) {
                s.spawn(|| {
                    let mut cx = Cx::new(im, cfg.clone());
                    let mut local = vec![];
                    loop {
                        let k = next.fetch_add(256, Ordering::Relaxed);
                        if k >= entries.len() {
                            break;
                        }
                        for &e in &entries[k..(k + 256).min(entries.len())] {
                            if intr.contains_key(&e) {
                                continue;
                            }
                            let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| leaf_snippet(&mut cx, e, max)));
                            if let Ok(Some(sn)) = r {
                                local.push((e, sn));
                            }
                        }
                    }
                    out.lock().unwrap().extend(local);
                });
            }
        });
        table.extend(out.into_inner().unwrap());
    }
    Arc::new(table)
}
