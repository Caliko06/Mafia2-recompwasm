//! fold: post-link size pass over a linked wasm module.
//!
//! **Minimal LEB128 re-encoding.** wasm-ld pads relocatable immediates (call targets, `global.get/set`,
//! memarg offsets) with 5-byte LEBs so a later link can patch them in place. After the final link that
//! padding is dead weight: every numeral is re-encoded at its minimal width. Semantics unchanged.
//!
//! **Identical Code Folding (exact + parametric).** Function bodies that are byte-identical except for their
//! literal constants (`i32/i64/f32/f64.const`) are folded into one shared body whose differing constants become
//! trailing parameters of the same type. Each original function index keeps a body: the parameterized thunk that
//! pushes its own constants and `call`s the shared body (one per distinct constant vector), or a forwarder to
//! that thunk. **No function index moves and no reference is rewritten**: exports, the elem table, direct calls
//! and the split loader keep pointing at the same indices, so the dispatch table, `x2w_icall` and wasm-split
//! element segments are untouched. `local.get/set/tee` inside the shared body is renumbered by the number of
//! appended parameters; the local declaration vector is unchanged, so local layout is preserved.
//!
//! **Branch hints (`--branch-hints`).** x2w objects carry the compiler's hints in an `x2w.bh` custom section that
//! wasm-ld relocates (R_WASM_FUNCTION_OFFSET_I32); fold maps them through the re-encoding into
//! `metadata.code.branch_hint` before the code section. Without the flag x2w.bh is dropped. Cost on mafia2:
//! 679,790 hints, +2.9 MiB raw / +1.17 MB zstd-19; live gain on the benchmark UNKNOWN (inside run-to-run noise).
//!
//!   x2w_rs fold --in mafia2.wasm --out folded.wasm [--report fold.json] [--no-icf] [--jobs N] [--branch-hints]

use std::time::Instant;

// ---------------------------------------------------------------- LEB128

#[inline]
pub(crate) fn rd_u32(b: &[u8], p: &mut usize) -> u32 {
    let mut v: u64 = 0;
    let mut s = 0;
    loop {
        let c = b[*p];
        *p += 1;
        v |= ((c & 0x7f) as u64) << s;
        if c & 0x80 == 0 {
            break;
        }
        s += 7;
    }
    v as u32
}

#[inline]
pub(crate) fn rd_sleb(b: &[u8], p: &mut usize) -> i64 {
    let mut v: i64 = 0;
    let mut s = 0;
    let mut c;
    loop {
        c = b[*p];
        *p += 1;
        v |= ((c & 0x7f) as i64) << s;
        s += 7;
        if c & 0x80 == 0 {
            break;
        }
    }
    if s < 64 && c & 0x40 != 0 {
        v |= -1i64 << s;
    }
    v
}

#[inline]
pub(crate) fn wr_u32(out: &mut Vec<u8>, mut v: u32) {
    loop {
        let byte = (v & 0x7f) as u8;
        v >>= 7;
        if v == 0 {
            out.push(byte);
            return;
        }
        out.push(byte | 0x80);
    }
}

#[inline]
pub(crate) fn wr_i64(out: &mut Vec<u8>, mut v: i64) {
    loop {
        let byte = (v & 0x7f) as u8;
        v >>= 7;
        let sign = byte & 0x40 != 0;
        if (v == 0 && !sign) || (v == -1 && sign) {
            out.push(byte);
            return;
        }
        out.push(byte | 0x80);
    }
}

#[inline]
fn leb_len_u32(mut v: u32) -> usize {
    let mut n = 1;
    while v >= 0x80 {
        v >>= 7;
        n += 1;
    }
    n
}

// ---------------------------------------------------------------- instruction walk

pub(crate) const F_NONE: u8 = 0; // opcode only (or prefixed op with no immediates)
pub(crate) const F_BLOCK: u8 = 1; // block/loop/if + blocktype
pub(crate) const F_ULEB: u8 = 2; // opcode + one u32 (br, br_if, global.*, table.*, mem.size/grow, call, return_call, ref.func)
pub(crate) const F_MEMARG: u8 = 3;
const F_I32: u8 = 4;
const F_I64: u8 = 5;
const F_F32: u8 = 6;
const F_F64: u8 = 7;
pub(crate) const F_BRTABLE: u8 = 8;
pub(crate) const F_CI: u8 = 9; // call_indirect / return_call_indirect: type + table
pub(crate) const F_FC: u8 = 10;
pub(crate) const F_FD: u8 = 11;
pub(crate) const F_FE: u8 = 12;
pub(crate) const F_SELECTT: u8 = 13;
pub(crate) const F_LOCAL: u8 = 14;

#[derive(Clone, Copy)]
pub(crate) struct Ins {
    pub(crate) start: u32,
    pub(crate) end: u32,
    pub(crate) fmt: u8,
    pub(crate) val: u64,
}

#[inline]
fn is_const(fmt: u8) -> bool {
    matches!(fmt, F_I32 | F_I64 | F_F32 | F_F64)
}

/// Decode one function body's instructions (starting after its local declarations). Every instruction must be
/// consumed exactly; a desync is a hard error, never a silent miscompile.
pub(crate) fn decode(b: &[u8], start: usize, out: &mut Vec<Ins>) -> Result<usize, String> {
    out.clear();
    let mut p = start;
    let mut depth: u32 = 0;
    loop {
        if p >= b.len() {
            return Err(format!("body overrun at {}", p));
        }
        let op = b[p];
        let s = p;
        p += 1;
        let (fmt, val) = match op {
            0x02 | 0x03 | 0x04 => {
                rd_sleb(b, &mut p);
                depth += 1;
                (F_BLOCK, 0)
            }
            0x0c | 0x0d => (F_ULEB, rd_u32(b, &mut p) as u64),
            0x0e => {
                let n = rd_u32(b, &mut p);
                for _ in 0..=n {
                    rd_u32(b, &mut p);
                }
                (F_BRTABLE, 0)
            }
            0x10 | 0x12 => (F_ULEB, rd_u32(b, &mut p) as u64),
            0x11 | 0x13 => {
                rd_u32(b, &mut p);
                rd_u32(b, &mut p);
                (F_CI, 0)
            }
            0x1c => {
                let n = rd_u32(b, &mut p);
                p += n as usize;
                (F_SELECTT, 0)
            }
            0x20 | 0x21 | 0x22 => (F_LOCAL, rd_u32(b, &mut p) as u64),
            0x23 | 0x24 | 0x25 | 0x26 | 0x3f | 0x40 => (F_ULEB, rd_u32(b, &mut p) as u64),
            0x28..=0x3e => {
                rd_u32(b, &mut p);
                rd_u32(b, &mut p);
                (F_MEMARG, 0)
            }
            0x41 => (F_I32, rd_sleb(b, &mut p) as u32 as u64),
            0x42 => (F_I64, rd_sleb(b, &mut p) as u64),
            0x43 => {
                p += 4;
                (F_F32, 0)
            }
            0x44 => {
                p += 8;
                (F_F64, 0)
            }
            0xd0 => {
                rd_sleb(b, &mut p); // heaptype
                (F_NONE, 0)
            }
            0xd2 => (F_ULEB, rd_u32(b, &mut p) as u64),
            0xfc => {
                let sub = rd_u32(b, &mut p);
                match sub {
                    8 | 10 | 12 | 14 => {
                        rd_u32(b, &mut p);
                        rd_u32(b, &mut p);
                    }
                    9 | 11 | 13 | 15 | 16 | 17 => {
                        rd_u32(b, &mut p);
                    }
                    _ => {}
                }
                (F_FC, sub as u64)
            }
            0xfd => {
                let sub = rd_u32(b, &mut p);
                match sub {
                    0..=11 => {
                        rd_u32(b, &mut p);
                        rd_u32(b, &mut p);
                    }
                    12 | 13 => p += 16,
                    21..=34 => p += 1,
                    84..=91 => {
                        rd_u32(b, &mut p);
                        rd_u32(b, &mut p);
                        p += 1;
                    }
                    92 | 93 => {
                        rd_u32(b, &mut p);
                        rd_u32(b, &mut p);
                    }
                    _ => {}
                }
                (F_FD, sub as u64)
            }
            0xfe => {
                let sub = rd_u32(b, &mut p);
                if sub == 3 {
                    p += 1; // atomic.fence reserved byte
                } else {
                    rd_u32(b, &mut p);
                    rd_u32(b, &mut p);
                }
                (F_FE, sub as u64)
            }
            _ => (F_NONE, 0),
        };
        if p > b.len() {
            return Err(format!("body truncated: op {:#x} at {}", op, s));
        }
        out.push(Ins { start: s as u32, end: p as u32, fmt, val });
        if op == 0x0b {
            if depth == 0 {
                return Ok(p);
            }
            depth -= 1;
        }
    }
}

pub(crate) fn parse_locals(code: &[u8]) -> Result<(usize, u32), String> {
    let mut p = 0usize;
    let n = rd_u32(code, &mut p);
    let mut total = 0u32;
    for _ in 0..n {
        let c = rd_u32(code, &mut p);
        let _t = code[p];
        p += 1;
        total = total.saturating_add(c);
    }
    Ok((p, total))
}

struct Body<'a> {
    code: &'a [u8],
    nparams: u32,
    nlocals: u32,
    ins: Vec<Ins>,
}

fn body_at<'a>(code_payload: &'a [u8], bodies: &[(u32, u32)], gi: u32, nparams: u32) -> Result<Body<'a>, String> {
    let (bo, bl) = bodies[gi as usize];
    let code = &code_payload[bo as usize..(bo + bl) as usize];
    let (lstart, nloc) = parse_locals(code)?;
    let mut ins = Vec::with_capacity(256);
    let end = decode(code, lstart, &mut ins)?;
    if end != code.len() {
        return Err(format!("fn {}: trailing bytes {} != {}", gi, end, code.len()));
    }
    Ok(Body { code, nparams, nlocals: nloc, ins })
}

/// Re-emit one instruction at minimal LEB width, renumbering locals and/or replacing a constant with
/// `local.get` of a trailing parameter.
fn emit_ins(code: &[u8], ins: &Ins, nparams: u32, shift: u32, vary: Option<&[bool]>, ci: &mut usize, cslot: &mut u32, out: &mut Vec<u8>) {
    let s = ins.start as usize;
    let e = ins.end as usize;
    let op = code[s];
    if is_const(ins.fmt) {
        if let Some(v) = vary {
            let k = *ci;
            *ci += 1;
            if v[k] {
                out.push(0x20);
                wr_u32(out, nparams + *cslot);
                *cslot += 1;
                return;
            }
        }
    }
    match ins.fmt {
        F_NONE | F_BLOCK | F_SELECTT | F_F32 | F_F64 => out.extend_from_slice(&code[s..e]),
        F_ULEB => {
            out.push(op);
            wr_u32(out, ins.val as u32);
        }
        F_LOCAL => {
            out.push(op);
            let idx = ins.val as u32;
            wr_u32(out, if idx >= nparams { idx + shift } else { idx });
        }
        F_MEMARG => {
            let mut p = s + 1;
            let a = rd_u32(code, &mut p);
            let o = rd_u32(code, &mut p);
            out.push(op);
            wr_u32(out, a);
            wr_u32(out, o);
        }
        F_BRTABLE => {
            let mut p = s + 1;
            let n = rd_u32(code, &mut p);
            out.push(op);
            wr_u32(out, n);
            for _ in 0..=n {
                let v = rd_u32(code, &mut p);
                wr_u32(out, v);
            }
        }
        F_CI => {
            let mut p = s + 1;
            let t = rd_u32(code, &mut p);
            let tb = rd_u32(code, &mut p);
            out.push(op);
            wr_u32(out, t);
            wr_u32(out, tb);
        }
        F_FC => {
            let sub = ins.val as u32;
            out.push(op);
            wr_u32(out, sub);
            let mut p = s + 1;
            let _ = rd_u32(code, &mut p);
            match sub {
                8 | 10 | 12 | 14 => {
                    let a = rd_u32(code, &mut p);
                    let b2 = rd_u32(code, &mut p);
                    wr_u32(out, a);
                    wr_u32(out, b2);
                }
                9 | 11 | 13 | 15 | 16 | 17 => {
                    let a = rd_u32(code, &mut p);
                    wr_u32(out, a);
                }
                _ => {}
            }
        }
        F_FD => {
            let sub = ins.val as u32;
            out.push(op);
            wr_u32(out, sub);
            let mut p = s + 1;
            let _ = rd_u32(code, &mut p);
            match sub {
                0..=11 | 92 | 93 => {
                    let a = rd_u32(code, &mut p);
                    let b2 = rd_u32(code, &mut p);
                    wr_u32(out, a);
                    wr_u32(out, b2);
                }
                12 | 13 => out.extend_from_slice(&code[p..p + 16]),
                21..=34 => out.push(code[p]),
                84..=91 => {
                    let a = rd_u32(code, &mut p);
                    let b2 = rd_u32(code, &mut p);
                    wr_u32(out, a);
                    wr_u32(out, b2);
                    out.push(code[p]);
                }
                _ => {}
            }
        }
        F_FE => {
            let sub = ins.val as u32;
            out.push(op);
            wr_u32(out, sub);
            let mut p = s + 1;
            let _ = rd_u32(code, &mut p);
            if sub == 3 {
                out.push(code[p]);
            } else {
                let a = rd_u32(code, &mut p);
                let b2 = rd_u32(code, &mut p);
                wr_u32(out, a);
                wr_u32(out, b2);
            }
        }
        _ => out.extend_from_slice(&code[s..e]),
    }
}

fn emit_body(b: &Body, shift: u32, vary: Option<&[bool]>, out: &mut Vec<u8>) {
    let mut p = 0usize;
    let n = rd_u32(b.code, &mut p);
    wr_u32(out, n);
    for _ in 0..n {
        let c = rd_u32(b.code, &mut p);
        let t = b.code[p];
        p += 1;
        wr_u32(out, c);
        out.push(t);
    }
    let (mut cslot, mut ci) = (0u32, 0usize);
    for ins in &b.ins {
        emit_ins(b.code, ins, b.nparams, shift, vary, &mut ci, &mut cslot, out);
    }
}

fn norm_hash(b: &Body) -> (u64, u64, u32) {
    let (lend, _) = parse_locals(b.code).expect("locals");
    let mut h1 = 0xcbf2_9ce4_8422_2325u64;
    let mut h2 = 0x8422_2325_cbf2_9ce4u64;
    let mut nconst = 0u32;
    let mix = |x: u64, h: &mut u64| {
        *h ^= x;
        *h = h.wrapping_mul(0x1000_0000_01b3);
    };
    mix(0x1000_0000_0000_0000 | b.nparams as u64, &mut h1);
    mix(0x2000_0000_0000_0000 | b.nlocals as u64, &mut h2);
    for x in &b.code[..lend] {
        mix(*x as u64 + 0x9e37_79b9_7f4a_7c15, &mut h1);
        mix(*x as u64 + 0x517c_c1b7_2722_0a95, &mut h2);
    }
    for ins in &b.ins {
        let tag = match ins.fmt {
            F_I32 => {
                nconst += 1;
                0xa1u64
            }
            F_I64 => {
                nconst += 1;
                0xa2
            }
            F_F32 => {
                nconst += 1;
                0xa3
            }
            F_F64 => {
                nconst += 1;
                0xa4
            }
            _ => 0x100 + ins.fmt as u64,
        };
        mix(tag, &mut h1);
        mix(tag ^ 0x5bf0_3635_1c9e_a1b3, &mut h2);
        if !is_const(ins.fmt) {
            for x in &b.code[ins.start as usize..ins.end as usize] {
                mix(*x as u64 + 0x2545_f491_4f6c_dd1d, &mut h1);
                mix(*x as u64 + 0x27d4_eb2f_1a3b_1c77, &mut h2);
            }
        }
    }
    (h1, h2, nconst)
}

fn same_skeleton(a: &Body, b: &Body) -> bool {
    if a.ins.len() != b.ins.len() || a.nlocals != b.nlocals || a.nparams != b.nparams {
        return false;
    }
    let (ae, _) = parse_locals(a.code).expect("la");
    let (be, _) = parse_locals(b.code).expect("lb");
    a.code[..ae] == b.code[..be]
        && a.ins.iter().zip(b.ins.iter()).all(|(x, y)| {
            x.fmt == y.fmt
                && (is_const(x.fmt) || a.code[x.start as usize..x.end as usize] == b.code[y.start as usize..y.end as usize])
        })
}

/// Each constant's value (float bits for f32/f64), in body order.
fn const_vals(b: &Body) -> Vec<u64> {
    b.ins
        .iter()
        .filter(|i| is_const(i.fmt))
        .map(|i| match i.fmt {
            F_F32 => u32::from_le_bytes(b.code[i.start as usize + 1..i.start as usize + 5].try_into().unwrap()) as u64,
            F_F64 => u64::from_le_bytes(b.code[i.start as usize + 1..i.start as usize + 9].try_into().unwrap()),
            _ => i.val,
        })
        .collect()
}

/// The constants a thunk pushes: those marked in `vary`, in body order.
fn varying_consts(b: &Body, vary: &[bool]) -> Vec<(u8, u64, u32, u32)> {
    b.ins
        .iter()
        .filter(|i| is_const(i.fmt))
        .zip(vary)
        .filter(|(_, &v)| v)
        .map(|(i, _)| (i.fmt, i.val, i.start, i.end))
        .collect()
}

fn const_key(b: &Body) -> Vec<u8> {
    let mut key = Vec::with_capacity(8 + b.ins.len() / 8);
    for i in &b.ins {
        match i.fmt {
            F_I32 | F_I64 => {
                key.push(i.fmt);
                key.extend_from_slice(&i.val.to_le_bytes());
            }
            F_F32 => {
                key.push(i.fmt);
                key.extend_from_slice(&b.code[i.start as usize + 1..i.start as usize + 5]);
            }
            F_F64 => {
                key.push(i.fmt);
                key.extend_from_slice(&b.code[i.start as usize + 1..i.start as usize + 9]);
            }
            _ => {}
        }
    }
    key
}

fn push_const(out: &mut Vec<u8>, fmt: u8, val: u64, code: &[u8], start: usize, end: usize) {
    match fmt {
        F_I32 => {
            out.push(0x41);
            wr_i64(out, val as u32 as i32 as i64);
        }
        F_I64 => {
            out.push(0x42);
            wr_i64(out, val as i64);
        }
        _ => out.extend_from_slice(&code[start..end]),
    }
}

/// `[locals=0] local.get 0..nparams (extra constants) call target end` — the parameterized thunk (or the
/// plain forwarder when there are no extra constants).
fn build_stub(nparams: u32, consts: &[(u8, u64, u32, u32)], code: &[u8], target: u32) -> Vec<u8> {
    let mut out = Vec::with_capacity(2 * nparams as usize + 4 * consts.len() + 8);
    out.push(0x00);
    for pi in 0..nparams {
        out.push(0x20);
        wr_u32(&mut out, pi);
    }
    for &(fmt, val, s, e) in consts {
        push_const(&mut out, fmt, val, code, s as usize, e as usize);
    }
    out.push(0x10);
    wr_u32(&mut out, target);
    out.push(0x0b);
    out
}

#[inline]
fn body_cost(len: usize) -> u64 {
    (1 + leb_len_u32(len as u32) + len) as u64
}

// ---------------------------------------------------------------- module IO

pub(crate) struct Sec {
    pub(crate) id: u8,
    pub(crate) payload: Vec<u8>,
}

pub(crate) fn split_sections(d: &[u8]) -> Vec<Sec> {
    let mut out = Vec::new();
    let mut p = 8usize;
    while p < d.len() {
        let id = d[p];
        p += 1;
        let n = rd_u32(d, &mut p) as usize;
        out.push(Sec { id, payload: d[p..p + n].to_vec() });
        p += n;
    }
    out
}

pub(crate) fn wrap(id: u8, payload: &[u8]) -> Vec<u8> {
    let mut v = Vec::with_capacity(payload.len() + 8);
    v.push(id);
    wr_u32(&mut v, payload.len() as u32);
    v.extend_from_slice(payload);
    v
}

pub(crate) struct Types {
    pub(crate) list: Vec<(Vec<u8>, Vec<u8>)>,
}

impl Types {
    pub(crate) fn parse(payload: &[u8]) -> Result<Types, String> {
        let mut p = 0usize;
        let n = rd_u32(payload, &mut p);
        let mut list = Vec::with_capacity(n as usize);
        for _ in 0..n {
            if payload[p] != 0x60 {
                return Err("only functypes supported".into());
            }
            p += 1;
            let np = rd_u32(payload, &mut p);
            let params = payload[p..p + np as usize].to_vec();
            p += np as usize;
            let nr = rd_u32(payload, &mut p);
            let results = payload[p..p + nr as usize].to_vec();
            p += nr as usize;
            list.push((params, results));
        }
        Ok(Types { list })
    }
    pub(crate) fn emit(&self) -> Vec<u8> {
        let mut v = Vec::new();
        wr_u32(&mut v, self.list.len() as u32);
        for (ps, rs) in &self.list {
            v.push(0x60);
            wr_u32(&mut v, ps.len() as u32);
            v.extend_from_slice(ps);
            wr_u32(&mut v, rs.len() as u32);
            v.extend_from_slice(rs);
        }
        v
    }
    pub(crate) fn intern(&mut self, ps: Vec<u8>, rs: Vec<u8>) -> u32 {
        for (i, (p, r)) in self.list.iter().enumerate() {
            if *p == ps && *r == rs {
                return i as u32;
            }
        }
        self.list.push((ps, rs));
        (self.list.len() - 1) as u32
    }
}

struct Group {
    members: Vec<u32>,
    rep_for: rustc_hash::FxHashMap<u32, u32>,
    const_types: Vec<u8>,
    /// Per constant of the body: true when the representatives disagree on it (only those become parameters).
    vary: Vec<bool>,
    /// Appended shared body, or `None` when the cluster has a single constant vector: then the representative keeps
    /// its own body verbatim (zero overhead on the common exact-duplicate case) and the rest forward to it.
    canon: Option<u32>,
}

/// emit_body that also carries branch hints: `hin` holds (offset of the hinted instruction from the body start,
/// hint), sorted; every one that starts an instruction lands in `hout` at that instruction's re-encoded offset.
fn emit_body_hints(b: &Body, shift: u32, vary: Option<&[bool]>, out: &mut Vec<u8>, hin: &[(u32, u8)], hout: &mut Vec<(u32, u8)>) {
    if hin.is_empty() {
        return emit_body(b, shift, vary, out);
    }
    let mut p = 0usize;
    let n = rd_u32(b.code, &mut p);
    wr_u32(out, n);
    for _ in 0..n {
        let c = rd_u32(b.code, &mut p);
        let t = b.code[p];
        p += 1;
        wr_u32(out, c);
        out.push(t);
    }
    let (mut cslot, mut ci) = (0u32, 0usize);
    let mut j = 0usize;
    for ins in &b.ins {
        while j < hin.len() && hin[j].0 < ins.start {
            j += 1;
        }
        if j < hin.len() && hin[j].0 == ins.start {
            let op = b.code[ins.start as usize];
            if op == 0x04 || op == 0x0d {
                hout.push((out.len() as u32, hin[j].1));
            }
            j += 1;
        }
        emit_ins(b.code, ins, b.nparams, shift, vary, &mut ci, &mut cslot, out);
    }
}

/// The x2w.bh custom section (host/obj.rs writes it, wasm-ld relocates it) as per-function hint lists, keyed by
/// defined-function index: (offset from the body start, hint). Entries that do not land on an `if`/`br_if` are dropped
/// and counted.
fn read_bh(secs: &[Sec], code_payload: &[u8], bodies: &[(u32, u32)]) -> (Vec<Vec<(u32, u8)>>, usize, usize) {
    let mut per: Vec<Vec<(u32, u8)>> = vec![vec![]; bodies.len()];
    let (mut ok, mut bad) = (0usize, 0usize);
    for s in secs.iter().filter(|s| s.id == 0) {
        let mut p = 0usize;
        let nl = rd_u32(&s.payload, &mut p) as usize;
        if &s.payload[p..p + nl] != b"x2w.bh" {
            continue;
        }
        p += nl;
        while p + 5 <= s.payload.len() {
            let v = u32::from_le_bytes([s.payload[p], s.payload[p + 1], s.payload[p + 2], s.payload[p + 3]]);
            let h = s.payload[p + 4];
            p += 5;
            let gi = bodies.partition_point(|&(bo, _)| bo <= v);
            if gi == 0 {
                bad += 1;
                continue;
            }
            let (bo, bl) = bodies[gi - 1];
            let rel = v - bo;
            if rel < bl && matches!(code_payload[v as usize], 0x04 | 0x0d) {
                per[gi - 1].push((rel, h));
                ok += 1;
            } else {
                bad += 1;
            }
        }
    }
    for v in per.iter_mut() {
        v.sort_unstable();
        v.dedup_by_key(|x| x.0);
    }
    (per, ok, bad)
}

pub fn fold(
    in_path: &str,
    out_path: &str,
    report_path: Option<&str>,
    do_icf: bool,
    jobs: usize,
    branch_hints: bool,
) -> Result<(), String> {
    let t0 = Instant::now();
    let data = std::fs::read(in_path).map_err(|e| e.to_string())?;
    let in_len = data.len();
    let mut secs = split_sections(&data);
    let mut types = Types::parse(&secs.iter().find(|s| s.id == 1).ok_or("no type section")?.payload)?;
    let fsec = secs.iter().find(|s| s.id == 3).ok_or("no function section")?.payload.clone();
    let mut fp = 0usize;
    let nfunc = rd_u32(&fsec, &mut fp) as usize;
    let mut ftypes = Vec::with_capacity(nfunc);
    for _ in 0..nfunc {
        ftypes.push(rd_u32(&fsec, &mut fp));
    }
    let code_payload = secs.iter().find(|s| s.id == 10).ok_or("no code section")?.payload.clone();
    let mut cp = 0usize;
    let ncode = rd_u32(&code_payload, &mut cp) as usize;
    if ncode != nfunc {
        return Err(format!("code/function mismatch {} vs {}", ncode, nfunc));
    }
    let mut bodies: Vec<(u32, u32)> = Vec::with_capacity(ncode);
    for _ in 0..ncode {
        let n = rd_u32(&code_payload, &mut cp) as usize;
        bodies.push((cp as u32, n as u32));
        cp += n;
    }
    let (bh_in, bh_ok, bh_bad) = read_bh(&secs, &code_payload, &bodies);
    let mut bh_out: Vec<(u32, Vec<(u32, u8)>)> = vec![];
    let imp_fn = if let Some(s) = secs.iter().find(|s| s.id == 2) {
        let mut p = 0usize;
        let n = rd_u32(&s.payload, &mut p);
        let mut c = 0usize;
        for _ in 0..n {
            let ml = rd_u32(&s.payload, &mut p) as usize;
            p += ml;
            let nl = rd_u32(&s.payload, &mut p) as usize;
            p += nl;
            let k = s.payload[p];
            p += 1;
            match k {
                0x00 => {
                    rd_u32(&s.payload, &mut p);
                    c += 1;
                }
                0x01 => {
                    p += 1; // reftype
                    let fl = rd_u32(&s.payload, &mut p);
                    rd_u32(&s.payload, &mut p);
                    if fl & 1 != 0 {
                        rd_u32(&s.payload, &mut p);
                    }
                }
                0x02 => {
                    let fl = rd_u32(&s.payload, &mut p);
                    rd_u32(&s.payload, &mut p);
                    if fl & 1 != 0 {
                        rd_u32(&s.payload, &mut p);
                    }
                }
                0x03 => p += 2,
                _ => return Err("bad import kind".into()),
            }
        }
        c
    } else {
        0
    };

    // ---- pass 1: decode + hash every body, in parallel over fixed chunks
    let nth = jobs.max(1).min(ncode.max(1));
    let chunk = (ncode + nth - 1) / nth;
    let mut metas: Vec<(u64, u64, u32)> = vec![(0, 0, 0); ncode];
    let mut err: Option<String> = None;
    let mut slices: Vec<&mut [(u64, u64, u32)]> = metas.chunks_mut(chunk).collect();
    std::thread::scope(|sc| {
        let mut hs = Vec::new();
        for (t, metas) in slices.drain(..).enumerate() {
            let lo = t * chunk;
            let ftypes = &ftypes;
            let bodies = &bodies;
            let code_payload = &code_payload;
            let types = &types.list;
            hs.push(
                std::thread::Builder::new()
                    .stack_size(64 << 20)
                    .spawn_scoped(sc, move || -> Result<(), String> {
                        for (i, out) in metas.iter_mut().enumerate() {
                            let gi = (lo + i) as u32;
                            let nparams = types[ftypes[gi as usize] as usize].0.len() as u32;
                            let body = body_at(code_payload, bodies, gi, nparams)?;
                            let (h1, h2, nc) = norm_hash(&body);
                            *out = (h1, h2, nc);
                        }
                        Ok(())
                    })
                    .unwrap(),
            );
        }
        for h in hs {
            if let Err(e) = h.join().unwrap() {
                if err.is_none() {
                    err = Some(e)
                }
            }
        }
    });
    if let Some(e) = err {
        return Err(format!("decode: {}", e));
    }
    let t_decode = t0.elapsed().as_secs_f64();

    // ---- pass 2: cluster, verify skeletons, cost each fold
    let mut buckets: rustc_hash::FxHashMap<(u32, u64, u64), Vec<u32>> = Default::default();
    for i in 0..ncode {
        buckets.entry((ftypes[i], metas[i].0, metas[i].1)).or_default().push(i as u32);
    }
    let mut cand: Vec<Vec<u32>> = buckets.into_values().filter(|v| v.len() > 1).collect();
    cand.sort_by_key(|v| v[0]);

    let mut plan: Vec<Group> = Vec::new();
    let mut member_group: rustc_hash::FxHashMap<u32, usize> = Default::default();
    let (mut clusters_seen, mut folded_fns) = (0u64, 0u64);
    let (mut exact_gain, mut param_gain) = (0u64, 0u64);
    let (mut canon_bytes, mut thunk_bytes, mut fwd_bytes) = (0u64, 0u64, 0u64);
    let mut scratch: Vec<u8> = Vec::new();
    let mut n_appended: usize = 0;
    if do_icf {
        for g in cand.iter() {
            clusters_seen += 1;
            let first = g[0];
            let np0 = types.list[ftypes[first as usize] as usize].0.len() as u32;
            let base = body_at(&code_payload, &bodies, first, np0)?;
            let mut ok = true;
            let mut reps: Vec<u32> = Vec::new();
            let mut rep_for: rustc_hash::FxHashMap<u32, u32> = Default::default();
            let mut vector_keys: Vec<Vec<u8>> = Vec::new();
            for &m in g.iter() {
                let mb = body_at(&code_payload, &bodies, m, np0)?;
                if !same_skeleton(&base, &mb) {
                    ok = false;
                    break;
                }
                let key = const_key(&mb);
                match vector_keys.iter().position(|k| *k == key) {
                    Some(i) => {
                        rep_for.insert(m, reps[i]);
                    }
                    None => {
                        vector_keys.push(key);
                        reps.push(m);
                        rep_for.insert(m, m);
                    }
                }
            }
            if !ok {
                continue;
            }
            // Only constants on which the representatives disagree become parameters; the rest stay inline in the
            // shared body (fewer params, shorter thunks, and V8 keeps folding them).
            let rep_vals: Vec<Vec<u64>> =
                reps.iter().map(|&r| body_at(&code_payload, &bodies, r, np0).map(|b| const_vals(&b))).collect::<Result<_, _>>()?;
            let vary: Vec<bool> = (0..rep_vals[0].len()).map(|c| rep_vals.iter().any(|v| v[c] != rep_vals[0][c])).collect();
            let mut const_types = Vec::new();
            for (c, i) in base.ins.iter().filter(|i| is_const(i.fmt)).enumerate() {
                if !vary[c] {
                    continue;
                }
                match i.fmt {
                    F_I32 => const_types.push(0x7f),
                    F_I64 => const_types.push(0x7e),
                    F_F32 => const_types.push(0x7d),
                    F_F64 => const_types.push(0x7c),
                    _ => {}
                }
            }
            let exact = reps.len() == 1;
            let k = if exact { 0 } else { const_types.len() as u32 };
            // Engines cap a signature at 1000 params (V8 kV8MaxWasmFunctionParams): skip a fold that would need more.
            if np0 + k > 1000 {
                continue;
            }
            // Exact clusters append nothing, so the index of the next appended body counts only parametric folds.
            let canon_idx = (imp_fn + ncode + n_appended) as u32;
            let old: u64 = g.iter().map(|&m| body_cost(bodies[m as usize].1 as usize)).sum();
            scratch.clear();
            emit_body(&base, k, if exact { None } else { Some(&vary) }, &mut scratch);
            let canon_cost = if exact { body_cost(scratch.len()) } else { body_cost(scratch.len()) };
            let mut new_cost = if exact {
                // the representative body doubles as the shared body: count it once here and skip its stub below
                let rep_body = body_at(&code_payload, &bodies, reps[0], np0)?;
                scratch.clear();
                emit_body(&rep_body, 0, None, &mut scratch);
                body_cost(scratch.len())
            } else {
                canon_cost
            };
            for &m in g.iter() {
                let mb = body_at(&code_payload, &bodies, m, np0)?;
                let is_rep = rep_for[&m] == m;
                if exact && is_rep {
                    continue; // kept verbatim, already counted
                }
                let target = if is_rep { canon_idx } else { rep_for[&m] + imp_fn as u32 };
                let consts: Vec<(u8, u64, u32, u32)> = if is_rep {
                    varying_consts(&mb, &vary)
                } else {
                    Vec::new()
                };
                let stub = build_stub(np0, &consts, mb.code, target);
                new_cost += body_cost(stub.len());
            }
            if new_cost < old {
                if k == 0 {
                    exact_gain += old - new_cost;
                } else {
                    param_gain += old - new_cost;
                }
                if !exact {
                    canon_bytes += canon_cost;
                }
                for &m in g.iter() {
                    if rep_for[&m] == m {
                        if exact {
                            let mb = body_at(&code_payload, &bodies, m, np0)?;
                            scratch.clear();
                            emit_body(&mb, 0, None, &mut scratch);
                            canon_bytes += body_cost(scratch.len());
                            continue;
                        }
                        let mb = body_at(&code_payload, &bodies, m, np0)?;
                        let consts = varying_consts(&mb, &vary);
                        thunk_bytes += body_cost(build_stub(np0, &consts, mb.code, canon_idx).len());
                    } else {
                        let mb = body_at(&code_payload, &bodies, m, np0)?;
                        fwd_bytes += body_cost(build_stub(np0, &[], mb.code, rep_for[&m] + imp_fn as u32).len());
                    }
                }
                folded_fns += g.len() as u64;
                if !exact {
                    n_appended += 1;
                }
                let gi = plan.len();
                for &m in g.iter() {
                    member_group.insert(m, gi);
                }
                plan.push(Group {
                    members: g.clone(),
                    rep_for,
                    const_types,
                    vary,
                    canon: if exact { None } else { Some(canon_idx) },
                });
            }
        }
    }

    // ---- pass 3: emit
    let mut new_types: Vec<u32> = Vec::with_capacity(plan.len());
    for g in plan.iter() {
        if let Some(_) = g.canon {
            let ty = ftypes[g.members[0] as usize] as usize;
            let (ps, rs) = types.list[ty].clone();
            let mut np = ps.clone();
            np.extend_from_slice(&g.const_types);
            new_types.push(types.intern(np, rs));
        }
    }

    let n_appended: usize = plan.iter().filter(|g| g.canon.is_some()).count();
    let mut out_code: Vec<u8> = Vec::with_capacity(code_payload.len());
    wr_u32(&mut out_code, (ncode + n_appended) as u32);
    let mut buf: Vec<u8> = Vec::with_capacity(1 << 16);
    for i in 0..ncode {
        let nparams = types.list[ftypes[i] as usize].0.len() as u32;
        let body = body_at(&code_payload, &bodies, i as u32, nparams)?;
        buf.clear();
        let mut hout: Vec<(u32, u8)> = vec![];
        match member_group.get(&(i as u32)) {
            None => emit_body_hints(&body, 0, None, &mut buf, &bh_in[i], &mut hout),
            Some(&gi) => {
                let g = &plan[gi];
                let is_rep = g.rep_for[&(i as u32)] == i as u32;
                if is_rep && g.canon.is_none() {
                    emit_body_hints(&body, 0, None, &mut buf, &bh_in[i], &mut hout);
                } else if is_rep {
                    let consts = varying_consts(&body, &g.vary);
                    buf = build_stub(nparams, &consts, body.code, g.canon.unwrap());
                } else {
                    buf = build_stub(nparams, &[], body.code, g.rep_for[&(i as u32)] + imp_fn as u32);
                }
            }
        }
        if !hout.is_empty() {
            bh_out.push(((imp_fn + i) as u32, hout));
        }
        wr_u32(&mut out_code, buf.len() as u32);
        out_code.extend_from_slice(&buf);
    }
    let mut app = 0usize;
    for g in plan.iter() {
        if g.canon.is_none() {
            continue; // exact cluster: the representative already holds this body
        }
        let first = g.members[0];
        let nparams = types.list[ftypes[first as usize] as usize].0.len() as u32;
        let body = body_at(&code_payload, &bodies, first, nparams)?;
        buf.clear();
        let mut hout: Vec<(u32, u8)> = vec![];
        emit_body_hints(&body, g.const_types.len() as u32, Some(&g.vary), &mut buf, &bh_in[first as usize], &mut hout);
        if !hout.is_empty() {
            bh_out.push(((imp_fn + ncode + app) as u32, hout));
        }
        app += 1;
        wr_u32(&mut out_code, buf.len() as u32);
        out_code.extend_from_slice(&buf);
    }

    let mut out_funcs: Vec<u8> = Vec::with_capacity(fsec.len() + 4 * plan.len());
    wr_u32(&mut out_funcs, (nfunc + n_appended) as u32);
    for t in &ftypes {
        wr_u32(&mut out_funcs, *t);
    }
    for t in &new_types {
        wr_u32(&mut out_funcs, *t);
    }

    let mut out: Vec<u8> = Vec::with_capacity(in_len);
    out.extend_from_slice(&data[..8]);
    let type_payload = types.emit();
    // metadata.code.branch_hint (must precede the code section): funcidx, then (offset from the body start, size 1, hint)
    let n_hints: usize = if branch_hints { bh_out.iter().map(|x| x.1.len()).sum() } else { 0 };
    let mut bh_payload: Vec<u8> = vec![];
    if n_hints > 0 {
        let nm = b"metadata.code.branch_hint";
        wr_u32(&mut bh_payload, nm.len() as u32);
        bh_payload.extend_from_slice(nm);
        wr_u32(&mut bh_payload, bh_out.len() as u32);
        for (fi, hs) in &bh_out {
            wr_u32(&mut bh_payload, *fi);
            wr_u32(&mut bh_payload, hs.len() as u32);
            for &(o, v) in hs {
                wr_u32(&mut bh_payload, o);
                bh_payload.push(1);
                bh_payload.push(v);
            }
        }
    }
    let is_bh = |s: &Sec| s.id == 0 && s.payload.len() > 7 && s.payload[0] == 6 && &s.payload[1..7] == b"x2w.bh";
    for s in secs.iter_mut() {
        if is_bh(s) {
            continue;
        }
        match s.id {
            1 => out.extend_from_slice(&wrap(1, &type_payload)),
            3 => out.extend_from_slice(&wrap(3, &out_funcs)),
            10 => {
                if n_hints > 0 {
                    out.extend_from_slice(&wrap(0, &bh_payload));
                }
                out.extend_from_slice(&wrap(10, &out_code))
            }
            _ => out.extend_from_slice(&wrap(s.id, &s.payload)),
        }
    }
    std::fs::write(out_path, &out).map_err(|e| e.to_string())?;

    let wall = t0.elapsed().as_secs_f64();
    if let Some(rp) = report_path {
        let rep = format!(
            "{{\"in_bytes\": {}, \"out_bytes\": {}, \"delta_bytes\": {}, \"in_functions\": {}, \"out_functions\": {}, \"clusters_seen\": {}, \"clusters_folded\": {}, \"folded_functions\": {}, \"exact_gain\": {}, \"param_gain\": {}, \"canonical_bytes\": {}, \"thunk_bytes\": {}, \"forwarder_bytes\": {}, \"decode_s\": {:.3}, \"wall_s\": {:.3}}}\n",
            in_len,
            out.len(),
            in_len as i64 - out.len() as i64,
            ncode,
            ncode + plan.len(),
            clusters_seen,
            plan.len(),
            folded_fns,
            exact_gain,
            param_gain,
            canon_bytes,
            thunk_bytes,
            fwd_bytes,
            t_decode,
            wall
        );
        std::fs::write(rp, rep).map_err(|e| e.to_string())?;
    }
    if branch_hints {
        println!("fold: branch hints {} in {} fns ({} relocated, {} off an if/br_if)", n_hints, bh_out.len(), bh_ok, bh_bad);
    }
    println!(
        "fold: {} -> {} B (-{} B, -{:.2} MiB) | fns {} -> {} | clusters 1..{} of {} folded ({} fns) | exact {:.2} MiB + param {:.2} MiB | canon {:.2} MiB thunk {:.2} MiB fwd {:.2} MiB | {:.2}s",
        in_len,
        out.len(),
        in_len - out.len(),
        (in_len - out.len()) as f64 / 1048576.0,
        ncode,
        ncode + n_appended,
        plan.len(),
        clusters_seen,
        folded_fns,
        exact_gain as f64 / 1048576.0,
        param_gain as f64 / 1048576.0,
        canon_bytes as f64 / 1048576.0,
        thunk_bytes as f64 / 1048576.0,
        fwd_bytes as f64 / 1048576.0,
        wall
    );
    Ok(())
}
