//! wasm binary encoding: LEB128, opcodes, and the Code builder (with relocations for object files).
#![allow(dead_code)]

pub fn uleb(out: &mut Vec<u8>, mut n: u64) {
    loop {
        let b = (n & 0x7f) as u8;
        n >>= 7;
        if n != 0 {
            out.push(b | 0x80);
        } else {
            out.push(b);
            return;
        }
    }
}

pub fn sleb(out: &mut Vec<u8>, mut n: i64) {
    loop {
        let b = (n & 0x7f) as u8;
        n >>= 7;
        if (n == 0 && b & 0x40 == 0) || (n == -1 && b & 0x40 != 0) {
            out.push(b);
            return;
        }
        out.push(b | 0x80);
    }
}

pub fn ul(n: u64) -> Vec<u8> {
    let mut v = Vec::new();
    uleb(&mut v, n);
    v
}

pub fn sl(n: i64) -> Vec<u8> {
    let mut v = Vec::new();
    sleb(&mut v, n);
    v
}

pub fn s32(v: i64) -> i64 {
    let v = v & 0xffff_ffff;
    if v & 0x8000_0000 != 0 {
        v - (1i64 << 32)
    } else {
        v
    }
}

/// vec(items): count + concatenation
pub fn vecb(items: &[Vec<u8>]) -> Vec<u8> {
    let mut v = ul(items.len() as u64);
    for i in items {
        v.extend_from_slice(i);
    }
    v
}

pub fn name(s: &str) -> Vec<u8> {
    let mut v = ul(s.len() as u64);
    v.extend_from_slice(s.as_bytes());
    v
}

/// uleb padded to 5 bytes (a relocatable index)
pub fn pad5(n: u32) -> [u8; 5] {
    let mut o = [0u8; 5];
    for k in 0..5 {
        o[k] = ((n >> (7 * k)) & 0x7f) as u8 | if k < 4 { 0x80 } else { 0 };
    }
    o
}

pub const I32: u8 = 0x7f;
pub const I64: u8 = 0x7e;
pub const F32: u8 = 0x7d;
pub const F64: u8 = 0x7c;
pub const V128: u8 = 0x7b;
pub const EXNREF: u8 = 0x69;
pub const F64_LOAD: u8 = 0x2b;
pub const F32_LOAD: u8 = 0x2a;
pub const I64_LOAD: u8 = 0x29;
pub const F64_STORE: u8 = 0x39;
pub const F32_STORE: u8 = 0x38;
pub const I64_STORE: u8 = 0x37;
pub const F32_EQ: u8 = 0x5b;
pub const F32_NE: u8 = 0x5c;
pub const F32_LT: u8 = 0x5d;
pub const F32_GT: u8 = 0x5e;
pub const F32_LE: u8 = 0x5f;
pub const F32_GE: u8 = 0x60;
pub const F64_EQ: u8 = 0x61;
pub const F64_NE: u8 = 0x62;
pub const F64_LT: u8 = 0x63;
pub const F64_GT: u8 = 0x64;
pub const F64_LE: u8 = 0x65;
pub const F64_GE: u8 = 0x66;
pub const F64_ABS: u8 = 0x99;
pub const F64_NEG: u8 = 0x9a;
pub const F64_CEIL: u8 = 0x9b;
pub const F64_FLOOR: u8 = 0x9c;
pub const F64_TRUNC: u8 = 0x9d;
pub const F64_NEAREST: u8 = 0x9e;
pub const F64_SQRT: u8 = 0x9f;
pub const F64_ADD: u8 = 0xa0;
pub const F64_SUB: u8 = 0xa1;
pub const F64_MUL: u8 = 0xa2;
pub const F64_DIV: u8 = 0xa3;
pub const F64_CVT_I32S: u8 = 0xb7;
pub const F64_CVT_I64S: u8 = 0xb9;
pub const F64_PROMOTE: u8 = 0xbb;
pub const F32_DEMOTE: u8 = 0xb6;
pub const BLOCK: u8 = 0x02;
pub const LOOP: u8 = 0x03;
pub const IF: u8 = 0x04;
pub const ELSE: u8 = 0x05;
pub const THROW: u8 = 0x08;
pub const END: u8 = 0x0b;
pub const BR: u8 = 0x0c;
pub const BR_IF: u8 = 0x0d;
pub const BR_TABLE: u8 = 0x0e;
pub const RETURN: u8 = 0x0f;
pub const CALL: u8 = 0x10;
pub const CALL_IND: u8 = 0x11;
pub const RET_CALL: u8 = 0x12;
pub const RET_CALL_IND: u8 = 0x13;
pub const TRY_TABLE: u8 = 0x1f;
pub const UNREACHABLE: u8 = 0x00;
pub const DROP: u8 = 0x1a;
pub const SELECT: u8 = 0x1b;
pub const LGET: u8 = 0x20;
pub const LSET: u8 = 0x21;
pub const LTEE: u8 = 0x22;
pub const GGET: u8 = 0x23;
pub const GSET: u8 = 0x24;
pub const EQZ: u8 = 0x45;
pub const EQ: u8 = 0x46;
pub const NE: u8 = 0x47;
pub const LT_S: u8 = 0x48;
pub const LT_U: u8 = 0x49;
pub const GT_S: u8 = 0x4a;
pub const GT_U: u8 = 0x4b;
pub const LE_S: u8 = 0x4c;
pub const LE_U: u8 = 0x4d;
pub const GE_S: u8 = 0x4e;
pub const GE_U: u8 = 0x4f;
pub const CLZ: u8 = 0x67;
pub const CTZ: u8 = 0x68;
pub const POPCNT: u8 = 0x69;
pub const ADD: u8 = 0x6a;
pub const SUB: u8 = 0x6b;
pub const MUL: u8 = 0x6c;
pub const DIV_S: u8 = 0x6d;
pub const DIV_U: u8 = 0x6e;
pub const REM_S: u8 = 0x6f;
pub const REM_U: u8 = 0x70;
pub const AND: u8 = 0x71;
pub const OR: u8 = 0x72;
pub const XOR: u8 = 0x73;
pub const SHL: u8 = 0x74;
pub const SHR_S: u8 = 0x75;
pub const SHR_U: u8 = 0x76;
pub const ROTL: u8 = 0x77;
pub const ROTR: u8 = 0x78;
pub const I64_ADD: u8 = 0x7c;
pub const I64_MUL: u8 = 0x7e;
pub const I64_DIV_S: u8 = 0x7f;
pub const I64_DIV_U: u8 = 0x80;
pub const I64_REM_S: u8 = 0x81;
pub const I64_REM_U: u8 = 0x82;
pub const I64_OR: u8 = 0x84;
pub const I64_SHL: u8 = 0x86;
pub const I64_SHR_S: u8 = 0x87;
pub const I64_SHR_U: u8 = 0x88;
pub const I64_NE: u8 = 0x52;
pub const WRAP: u8 = 0xa7;
pub const X64S: u8 = 0xac;
pub const X64U: u8 = 0xad;
pub const EXT8S: u8 = 0xc0;
pub const EXT16S: u8 = 0xc1;

// WebAssembly Threads / Atomics (prefix 0xFE): every 8/16-bit RMW sub-opcode is op32+2 / op32+3.
pub const ATOMIC_PREFIX: u8 = 0xfe;
pub const ATOMIC_FENCE: u8 = 0x03;
pub const ATOMIC_RMW_ADD: u8 = 0x1e;
pub const ATOMIC_RMW_SUB: u8 = 0x25;
pub const ATOMIC_RMW_AND: u8 = 0x2c;
pub const ATOMIC_RMW_OR: u8 = 0x33;
pub const ATOMIC_RMW_XOR: u8 = 0x3a;
pub const ATOMIC_RMW_XCHG: u8 = 0x41;
pub const ATOMIC_RMW_CMPXCHG: u8 = 0x48;

pub fn ld_op(w: u32) -> u8 {
    match w {
        32 => 0x28,
        8 => 0x2d,
        _ => 0x2f,
    }
}
pub fn lds_op(w: u32) -> u8 {
    if w == 8 {
        0x2c
    } else {
        0x2e
    }
}
pub fn st_op(w: u32) -> u8 {
    match w {
        32 => 0x36,
        8 => 0x3a,
        _ => 0x3b,
    }
}
pub fn mask_of(w: u32) -> u32 {
    match w {
        8 => 0xff,
        16 => 0xffff,
        _ => 0xffff_ffff,
    }
}

/// relocation target space
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Space {
    F, // function index
    G, // global index
    D, // data symbol
    TT, // table symbol
    Ty, // type index
}

#[derive(Clone, Copy, Debug)]
pub struct Rel {
    pub off: usize,
    pub rtype: u8,
    pub space: Space,
    pub k: u32,
    pub addend: i64,
}

pub struct Code {
    pub b: Vec<u8>,
    pub rel: Option<Vec<Rel>>,
    pub g: u32, // guest base: memory offset of every guest access
    pub local_ops: Vec<(usize, u32)>,
    pub hints: Vec<(usize, u8)>,
}

impl Code {
    pub fn new(g: u32) -> Code {
        Code { b: Vec::with_capacity(256), rel: None, g, local_ops: Vec::with_capacity(64), hints: Vec::new() }
    }
    #[inline]
    pub fn hint(&mut self, val: u8) {
        self.hints.push((self.b.len(), val));
    }
    #[inline]
    pub fn op(&mut self, x: u8) {
        self.b.push(x);
    }
    #[inline]
    pub fn ops(&mut self, xs: &[u8]) {
        self.b.extend_from_slice(xs);
    }
    #[inline]
    pub fn i32(&mut self, v: i64) {
        self.b.push(0x41);
        sleb(&mut self.b, s32(v));
    }
    #[inline]
    pub fn i64(&mut self, v: i64) {
        self.b.push(0x42);
        sleb(&mut self.b, v);
    }
    #[inline]
    pub fn get(&mut self, k: u32) {
        // Peephole: `local.set k; local.get k` is `local.tee k`. local_ops ends at a real opcode (never an immediate),
        // and nothing can branch between two adjacent instructions.
        if let Some(&(off, last)) = self.local_ops.last() {
            if last == k && off + 1 == self.b.len() && self.b[off - 1] == LSET {
                self.b[off - 1] = LTEE;
                return;
            }
        }
        self.local_ops.push((self.b.len() + 1, k));
        self.b.push(LGET);
        if k < 128 {
            self.b.push(k as u8);
        } else {
            self.b.push(0);
        }
    }
    #[inline]
    pub fn set(&mut self, k: u32) {
        self.local_ops.push((self.b.len() + 1, k));
        self.b.push(LSET);
        if k < 128 {
            self.b.push(k as u8);
        } else {
            self.b.push(0);
        }
    }
    #[inline]
    pub fn tee(&mut self, k: u32) {
        self.local_ops.push((self.b.len() + 1, k));
        self.b.push(LTEE);
        if k < 128 {
            self.b.push(k as u8);
        } else {
            self.b.push(0);
        }
    }
    pub fn gget(&mut self, k: u32) {
        self.b.push(GGET);
        self.idx(7, Space::G, k);
    }
    pub fn gset(&mut self, k: u32) {
        self.b.push(GSET);
        self.idx(7, Space::G, k);
    }
    pub fn idx(&mut self, rtype: u8, space: Space, k: u32) {
        match &mut self.rel {
            None => uleb(&mut self.b, k as u64),
            Some(r) => {
                r.push(Rel { off: self.b.len(), rtype, space, k, addend: 0 });
                self.b.extend_from_slice(&pad5(k));
            }
        }
    }
    pub fn memarg(&mut self, align: u8, off: u32) {
        self.b.push(align);
        uleb(&mut self.b, off as u64);
    }
    /// guest load (offset G) or host load at `off`
    pub fn load(&mut self, w: u32, off: Option<u32>, signed: bool) {
        self.b.push(if signed { lds_op(w) } else { ld_op(w) });
        let o = off.unwrap_or(self.g);
        self.memarg(0, o);
    }
    #[inline]
    pub fn ld(&mut self, w: u32) {
        self.load(w, None, false);
    }
    pub fn store(&mut self, w: u32, off: Option<u32>) {
        self.b.push(st_op(w));
        let o = off.unwrap_or(self.g);
        self.memarg(0, o);
    }
    #[inline]
    pub fn stg(&mut self, w: u32) {
        self.store(w, None);
    }
    #[inline]
    pub fn atomic_fence(&mut self) {
        self.ops(&[ATOMIC_PREFIX, ATOMIC_FENCE, 0x00]);
    }
    /// Atomic RMW / cmpxchg at guest base with natural alignment (align = 0/1/2 for 8/16/32-bit).
    #[inline]
    pub fn atomic_mem(&mut self, op32: u8, w: u32) {
        let (sub, align) = match w {
            8 => (op32 + 2, 0u8),
            16 => (op32 + 3, 1u8),
            _ => (op32, 2u8),
        };
        self.b.push(ATOMIC_PREFIX);
        self.b.push(sub);
        let g = self.g;
        self.memarg(align, g);
    }
    /// raw opcode + guest memarg (f32/f64/i64 loads and stores)
    pub fn gmem(&mut self, opc: u8) {
        self.b.push(opc);
        let g = self.g;
        self.memarg(0, g);
    }
    /// raw opcode + explicit memarg offset
    pub fn gmem_off(&mut self, opc: u8, off: u32) {
        self.b.push(opc);
        self.memarg(0, off);
    }
    pub fn br(&mut self, d: u32, cond: bool) {
        self.b.push(if cond { BR_IF } else { BR });
        uleb(&mut self.b, d as u64);
    }
    pub fn rel_pad(&mut self, rtype: u8, space: Space, k: u32, addend: i64) {
        let off = self.b.len();
        self.rel.as_mut().expect("rel").push(Rel { off, rtype, space, k, addend });
        self.b.extend_from_slice(&pad5(0));
    }
    pub fn load_ht(&mut self, addend: i64) {
        self.ops(&[0x28, 2]);
        self.rel_pad(3, Space::D, 0, addend);
    }
    pub fn call(&mut self, f: u32, tail: bool) {
        self.b.push(if tail { RET_CALL } else { CALL });
        self.idx(0, Space::F, f);
    }
    pub fn call_ind(&mut self, type_idx: u32, table_idx: u32, tail: bool) {
        self.b.push(if tail { RET_CALL_IND } else { CALL_IND });
        if self.rel.is_some() {
            self.rel_pad(6, Space::Ty, type_idx, 0);
            self.rel_pad(20, Space::TT, table_idx, 0);
        } else {
            uleb(&mut self.b, type_idx as u64);
            uleb(&mut self.b, table_idx as u64);
        }
    }
    pub fn throw(&mut self, tag_idx: u32) {
        self.b.push(THROW);
        uleb(&mut self.b, tag_idx as u64);
    }
    /// In-place 1-byte ULEB local remapping: trims unused locals per function without shifting byte offsets
    /// (preserves both reloc.CODE and metadata.code.branch_hint offsets).
    pub fn finalize_locals(
        &mut self,
        param_map: &[(u32, u32)],
        i64_lo: u32,
        f64_lo: u32,
        v128_lo: u32,
        f32_lo: u32,
        f64x_lo: u32,
    ) -> (Vec<u8>, usize, Vec<(usize, u8)>) {
        let mut phys = [255u8; crate::x87::LOCAL_END];
        for &(vk, pk) in param_map {
            phys[vk as usize] = pk as u8;
        }
        let mut used = [false; crate::x87::LOCAL_END];
        for &(_, k) in &self.local_ops {
            if phys[k as usize] == 255 {
                used[k as usize] = true;
            }
        }
        let mut nxt = param_map.len() as u8;
        let mut groups: Vec<(u32, u8)> = Vec::with_capacity(5);
        // i32: 0..i64_lo plus L_XDIRTY and L_STK_I32..L_STK_F32
        let mut cnt = 0u32;
        for k in 0..i64_lo as usize {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        for k in crate::x87::L_XDIRTY as usize..crate::x87::L_STK_F32 as usize {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        if cnt > 0 {
            groups.push((cnt, I32));
        }
        // i64: i64_lo..f64_lo
        cnt = 0;
        for k in i64_lo as usize..f64_lo as usize {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        if cnt > 0 {
            groups.push((cnt, I64));
        }
        // f64: f64_lo..v128_lo plus f64x_lo..X87_END plus L_STK_F64..LOCAL_END
        cnt = 0;
        for k in f64_lo as usize..v128_lo as usize {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        for k in f64x_lo as usize..crate::x87::X87_END {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        for k in crate::x87::L_STK_F64 as usize..used.len() {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        if cnt > 0 {
            groups.push((cnt, F64));
        }
        // v128: v128_lo..f32_lo
        cnt = 0;
        for k in v128_lo as usize..f32_lo as usize {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        if cnt > 0 {
            groups.push((cnt, V128));
        }
        // f32: f32_lo..f64x_lo plus L_STK_F32..L_STK_F64
        cnt = 0;
        for k in f32_lo as usize..f64x_lo as usize {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        for k in crate::x87::L_STK_F32 as usize..crate::x87::L_STK_F64 as usize {
            if used[k] {
                phys[k] = nxt;
                nxt += 1;
                cnt += 1;
            }
        }
        if cnt > 0 {
            groups.push((cnt, F32));
        }
        assert!(nxt < 128, "too many physical locals: {}", nxt);
        for &(off, k) in &self.local_ops {
            self.b[off] = phys[k as usize];
        }
        let mut locs = ul(groups.len() as u64);
        for (c, ty) in groups {
            uleb(&mut locs, c as u64);
            locs.push(ty);
        }
        let blen = locs.len() + self.b.len();
        let mut out = Vec::with_capacity(blen + 5);
        uleb(&mut out, blen as u64);
        let rel_base = out.len() + locs.len();
        out.extend_from_slice(&locs);
        out.extend_from_slice(&self.b);
        let hints = self.hints.iter().map(|&(off, val)| (locs.len() + off, val)).collect();
        (out, rel_base, hints)
    }
    pub fn f64(&mut self, v: f64) {
        self.b.push(0x44);
        self.b.extend_from_slice(&v.to_le_bytes());
    }
    pub fn f32c(&mut self, v: f32) {
        self.b.push(0x43);
        self.b.extend_from_slice(&v.to_le_bytes());
    }
    pub fn mask(&mut self, w: u32) {
        if w != 32 {
            self.i32(mask_of(w) as i64);
            self.op(AND);
        }
    }
    pub fn sx(&mut self, w: u32) {
        if w == 8 {
            self.op(EXT8S);
        } else if w == 16 {
            self.op(EXT16S);
        }
    }
    pub fn uleb(&mut self, n: u64) {
        uleb(&mut self.b, n);
    }
}
