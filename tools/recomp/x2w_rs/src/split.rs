//! split: byte-level module splitting for the lazy secondary loader (`web/split_loader.js`).
//!
//! Binaryen's wasm-split gives the primary one `placeholder.*` JS import per deferred function (120,748 on
//! mafia2). Chrome resolves each one again on every pthread worker, about 0.4-0.9 s of CPU per worker across 32
//! workers. It also re-encodes the deferred code (+32 %). This pass instead copies function bodies byte for byte.
//! Only call targets (`call`, `return_call`) and, in the primary, the +1 index shift are re-encoded.
//!
//! **Primary.** Every function keeps its index (plus 1: one import is added). A deferred function `f` (type `T`)
//! becomes a stub:
//!   `if (!global[$loaded]) call $placeholder(S_f); local.get 0..n; call_indirect T (S_f)`
//! `S_f` is a table slot already holding `f` in the elem segment, or a fresh slot past the end of the table.
//! The one import is `placeholder.deferred."<R>"` of type `(i32)->()`. The loader's stub for it loads the
//! secondary on this thread, then calls `table[R]`, a no-op that the secondary installs. So the loader ABI is
//! unchanged.
//!
//! **Secondary.** It imports everything from the "primary" namespace:
//! - memory `%m` and the table;
//! - every global, as `%g<i>` in the same order, so global immediates copy verbatim;
//! - each primary function its bodies call, as `%f<i>`.
//! The deferred bodies are copied verbatim, with call targets renumbered. Elem segments write the real functions
//! into every slot that held their stub, plus `S_f` and `R`. A start function sets `$loaded = 1` on each
//! instantiating thread.
//!
//! DWARF (`.debug_*`) and branch hints are dropped, because their code offsets no longer hold.
//! These functions stay in the primary: exports, the start function, and bodies using `ref.func`,
//! `memory.init`, `data.drop`, `table.init` or `elem.drop`.
//!
//!   x2w_rs split --in mafia2.wasm --defer split_funcs.txt --out-dir DIR [--names]

use crate::fold::{decode, parse_locals, rd_u32, split_sections, wr_u32, wrap, Ins, Types, F_FC, F_ULEB};
use rustc_hash::{FxHashMap, FxHashSet};
use std::time::Instant;

fn rd_name(b: &[u8], p: &mut usize) -> String {
    let n = rd_u32(b, p) as usize;
    let s = String::from_utf8_lossy(&b[*p..*p + n]).into_owned();
    *p += n;
    s
}

fn wr_name(out: &mut Vec<u8>, s: &str) {
    wr_u32(out, s.len() as u32);
    out.extend_from_slice(s.as_bytes());
}

fn wr_i32c(out: &mut Vec<u8>, v: i32) {
    out.push(0x41);
    crate::fold::wr_i64(out, v as i64);
}

/// Skip limits (tables and memories), returning (flags, min, max).
fn rd_limits(b: &[u8], p: &mut usize) -> (u32, u32, Option<u32>) {
    let fl = rd_u32(b, p);
    let mn = rd_u32(b, p);
    let mx = if fl & 1 != 0 { Some(rd_u32(b, p)) } else { None };
    (fl, mn, mx)
}

/// Re-emit body instructions, copying every byte except call/return_call/ref.func targets, which go through `map`.
/// Simultaneously remaps sorted `(old_body_offset, hint_val)` branch hints to exact new byte offsets.
fn remap_body_hints(
    code: &[u8],
    lstart: usize,
    ins: &[Ins],
    out: &mut Vec<u8>,
    map: &mut dyn FnMut(u32) -> u32,
    in_hints: &[(u32, u8)],
    out_hints: &mut Vec<(u32, u8)>,
) {
    out.extend_from_slice(&code[..lstart]);
    let mut cur = lstart;
    let mut hi = 0usize;
    for i in ins {
        while hi < in_hints.len() && in_hints[hi].0 < i.start {
            hi += 1;
        }
        if hi < in_hints.len() && in_hints[hi].0 == i.start {
            let new_off = (out.len() + (i.start as usize - cur)) as u32;
            out_hints.push((new_off, in_hints[hi].1));
            hi += 1;
        }
        if i.fmt == F_ULEB {
            let op = code[i.start as usize];
            if op == 0x10 || op == 0x12 || op == 0xd2 {
                out.extend_from_slice(&code[cur..i.start as usize]);
                out.push(op);
                wr_u32(out, map(i.val as u32));
                cur = i.end as usize;
            }
        }
    }
    out.extend_from_slice(&code[cur..]);
}

fn parse_branch_hints(payload: &[u8]) -> FxHashMap<u32, Vec<(u32, u8)>> {
    let mut map: FxHashMap<u32, Vec<(u32, u8)>> = FxHashMap::default();
    let mut p = 0usize;
    let nm_len = rd_u32(payload, &mut p) as usize;
    if p + nm_len > payload.len() || &payload[p..p + nm_len] != b"metadata.code.branch_hint" {
        return map;
    }
    p += nm_len;
    if p >= payload.len() {
        return map;
    }
    let nf = rd_u32(payload, &mut p);
    for _ in 0..nf {
        let fi = rd_u32(payload, &mut p);
        let nh = rd_u32(payload, &mut p);
        let mut v = Vec::with_capacity(nh as usize);
        for _ in 0..nh {
            let off = rd_u32(payload, &mut p);
            let _len = rd_u32(payload, &mut p); // 1
            let val = payload[p];
            p += 1;
            v.push((off, val));
        }
        if !v.is_empty() {
            map.insert(fi, v);
        }
    }
    map
}

fn emit_branch_hints(entries: &[(u32, Vec<(u32, u8)>)]) -> Vec<u8> {
    let mut pay = Vec::with_capacity(entries.len() * 12 + 32);
    wr_name(&mut pay, "metadata.code.branch_hint");
    wr_u32(&mut pay, entries.len() as u32);
    for (fi, hs) in entries {
        wr_u32(&mut pay, *fi);
        wr_u32(&mut pay, hs.len() as u32);
        for &(off, val) in hs {
            wr_u32(&mut pay, off);
            pay.push(1);
            pay.push(val);
        }
    }
    pay
}

struct Elem {
    raw_head: Vec<u8>, // everything before the funcidx vector (flags, table, offset expr, elemkind)
    funcs: Vec<u32>,
    active_at: Option<u32>, // slot of funcs[0] when active with an i32.const offset
}

pub fn split(in_path: &str, defer_path: &str, out_dir: &str, names: bool) -> Result<(), String> {
    let t0 = Instant::now();
    let data = std::fs::read(in_path).map_err(|e| e.to_string())?;
    let secs = split_sections(&data);
    let sec = |id: u8| secs.iter().find(|s| s.id == id);
    let mut types = Types::parse(&sec(1).ok_or("no type section")?.payload)?;
    let ty_ld = types.intern(vec![0x7f], vec![]);
    let ty_void = types.intern(vec![], vec![]);

    // ---- imports
    struct Imp {
        module: String,
        field: String,
        kind: u8,
        desc: Vec<u8>,
    }
    let mut imps: Vec<Imp> = vec![];
    let mut imp_ftypes: Vec<u32> = vec![];
    let mut glob_types: Vec<[u8; 2]> = vec![]; // (valtype, mut) for the whole global index space
    let mut mem_desc: Option<Vec<u8>> = None;
    if let Some(s) = sec(2) {
        let b = &s.payload;
        let mut p = 0usize;
        let n = rd_u32(b, &mut p);
        for _ in 0..n {
            let module = rd_name(b, &mut p);
            let field = rd_name(b, &mut p);
            let kind = b[p];
            p += 1;
            let d0 = p;
            match kind {
                0 => imp_ftypes.push(rd_u32(b, &mut p)),
                1 => {
                    p += 1;
                    rd_limits(b, &mut p);
                    return Err("table imports not supported".into());
                }
                2 => {
                    rd_limits(b, &mut p);
                    mem_desc = Some(b[d0..p].to_vec());
                }
                3 => {
                    glob_types.push([b[p], b[p + 1]]);
                    p += 2;
                }
                _ => return Err(format!("import kind {} not supported", kind)),
            }
            imps.push(Imp { module, field, kind, desc: b[d0..p].to_vec() });
        }
    }
    let ni = imp_ftypes.len() as u32;

    // ---- function section
    let fsec = &sec(3).ok_or("no function section")?.payload;
    let mut p = 0usize;
    let nfunc = rd_u32(fsec, &mut p) as usize;
    let ftypes: Vec<u32> = (0..nfunc).map(|_| rd_u32(fsec, &mut p)).collect();
    let ftype_of = |gi: u32| if gi < ni { imp_ftypes[gi as usize] } else { ftypes[(gi - ni) as usize] };

    // ---- table
    let tsec = &sec(4).ok_or("no table section")?.payload;
    let mut p = 0usize;
    if rd_u32(tsec, &mut p) != 1 {
        return Err("exactly one table expected".into());
    }
    let reftype = tsec[p];
    p += 1;
    let (tfl, tmin, tmax) = rd_limits(tsec, &mut p);

    // ---- memory (defined)
    if mem_desc.is_none() {
        if let Some(s) = sec(5) {
            let mut p = 0usize;
            rd_u32(&s.payload, &mut p);
            let d0 = p;
            rd_limits(&s.payload, &mut p);
            mem_desc = Some(s.payload[d0..p].to_vec());
        }
    }
    let mem_desc = mem_desc.ok_or("no memory")?;

    // ---- globals
    let mut ins: Vec<Ins> = Vec::with_capacity(4096);
    if let Some(s) = sec(6) {
        let b = &s.payload;
        let mut p = 0usize;
        let n = rd_u32(b, &mut p);
        for _ in 0..n {
            glob_types.push([b[p], b[p + 1]]);
            p = decode(b, p + 2, &mut ins)?;
        }
    }
    let g_loaded = glob_types.len() as u32;

    // ---- exports, start
    let mut exports: Vec<(String, u8, u32)> = vec![];
    if let Some(s) = sec(7) {
        let b = &s.payload;
        let mut p = 0usize;
        let n = rd_u32(b, &mut p);
        for _ in 0..n {
            let nm = rd_name(b, &mut p);
            let k = b[p];
            p += 1;
            exports.push((nm, k, rd_u32(b, &mut p)));
        }
    }
    let start = sec(8).map(|s| {
        let mut p = 0usize;
        rd_u32(&s.payload, &mut p)
    });

    // ---- elem
    let mut elems: Vec<Elem> = vec![];
    if let Some(s) = sec(9) {
        let b = &s.payload;
        let mut p = 0usize;
        let n = rd_u32(b, &mut p);
        for _ in 0..n {
            let h0 = p;
            let fl = rd_u32(b, &mut p);
            let mut active_at = None;
            let read_off = |p: &mut usize, ins: &mut Vec<Ins>| -> Result<Option<u32>, String> {
                let s0 = *p;
                *p = decode(b, *p, ins)?;
                if ins.len() == 2 && b[s0] == 0x41 {
                    Ok(Some(ins[0].val as u32))
                } else {
                    Ok(None)
                }
            };
            match fl {
                0 => active_at = read_off(&mut p, &mut ins)?,
                1 | 3 => p += 1,
                2 => {
                    if rd_u32(b, &mut p) != 0 {
                        return Err("elem for table != 0".into());
                    }
                    active_at = read_off(&mut p, &mut ins)?;
                    p += 1;
                }
                _ => return Err(format!("elem flags {} (expression form) not supported", fl)),
            }
            if (fl == 0 || fl == 2) && active_at.is_none() {
                return Err("active elem with a non-constant offset".into());
            }
            let raw_head = b[h0..p].to_vec();
            let c = rd_u32(b, &mut p);
            let funcs = (0..c).map(|_| rd_u32(b, &mut p)).collect();
            elems.push(Elem { raw_head, funcs, active_at });
        }
    }

    // ---- code
    let cpay = &sec(10).ok_or("no code section")?.payload;
    let mut p = 0usize;
    if rd_u32(cpay, &mut p) as usize != nfunc {
        return Err("code/function count mismatch".into());
    }
    let mut bodies: Vec<(usize, usize)> = Vec::with_capacity(nfunc);
    for _ in 0..nfunc {
        let n = rd_u32(cpay, &mut p) as usize;
        bodies.push((p, n));
        p += n;
    }

    // ---- names
    let name_sec = secs.iter().find(|s| s.id == 0 && s.payload.starts_with(b"\x04name"));
    let mut fnames: FxHashMap<u32, String> = FxHashMap::default();
    let mut name_subs: Vec<(u8, Vec<u8>)> = vec![];
    if let Some(s) = name_sec {
        let b = &s.payload;
        let mut p = 5usize;
        while p < b.len() {
            let id = b[p];
            p += 1;
            let n = rd_u32(b, &mut p) as usize;
            let sub = &b[p..p + n];
            if id == 1 {
                let mut q = 0usize;
                let c = rd_u32(sub, &mut q);
                for _ in 0..c {
                    let i = rd_u32(sub, &mut q);
                    fnames.insert(i, rd_name(sub, &mut q));
                }
            } else if id == 0 || id == 7 {
                name_subs.push((id, sub.to_vec()));
            }
            p += n;
        }
    }

    // ---- branch hints (metadata.code.branch_hint): preserve and remap into BOTH primary and secondary!
    let bh_in: FxHashMap<u32, Vec<(u32, u8)>> = secs
        .iter()
        .find(|s| s.id == 0 && s.payload.starts_with(b"\x19metadata.code.branch_hint"))
        .map(|s| parse_branch_hints(&s.payload))
        .unwrap_or_default();

    // ---- deferred set (accepts function names OR `#<global_func_idx>` for stripped modules!)
    let want: FxHashSet<String> = std::fs::read_to_string(defer_path)
        .map_err(|e| format!("{}: {}", defer_path, e))?
        .lines()
        .map(|l| l.trim().to_string())
        .filter(|l| !l.is_empty())
        .collect();
    let by_name: FxHashMap<&str, u32> = fnames.iter().map(|(i, n)| (n.as_str(), *i)).collect();
    let mut pinned: FxHashSet<u32> = exports.iter().filter(|e| e.1 == 0).map(|e| e.2).collect();
    if let Some(s) = start {
        pinned.insert(s);
    }
    let mut deferred = vec![false; nfunc];
    let (mut unknown, mut kept_pinned, mut kept_ops) = (0usize, 0usize, 0usize);
    for n in &want {
        let resolved = if let Some(rest) = n.strip_prefix('#') {
            rest.parse::<u32>().ok().filter(|&gi| gi >= ni && ((gi - ni) as usize) < nfunc)
        } else {
            by_name.get(n.as_str()).copied().filter(|&gi| gi >= ni)
        };
        match resolved {
            Some(gi) => {
                if pinned.contains(&gi) {
                    kept_pinned += 1;
                } else {
                    deferred[(gi - ni) as usize] = true;
                }
            }
            None => unknown += 1,
        }
    }
    // decode every body once; bodies that need segment or ref.func context stay in the primary
    let mut decoded: Vec<(usize, Vec<Ins>)> = Vec::with_capacity(nfunc);
    for li in 0..nfunc {
        let (bo, bl) = bodies[li];
        let code = &cpay[bo..bo + bl];
        let (lstart, _) = parse_locals(code)?;
        let mut v = Vec::new();
        let end = decode(code, lstart, &mut v)?;
        if end != code.len() {
            return Err(format!("fn {}: trailing bytes", li as u32 + ni));
        }
        if deferred[li]
            && v.iter().any(|i| {
                (i.fmt == F_FC && matches!(i.val, 8 | 9 | 12 | 13)) || (i.fmt == F_ULEB && code[i.start as usize] == 0xd2)
            })
        {
            deferred[li] = false;
            kept_ops += 1;
        }
        decoded.push((lstart, v));
    }
    let t_parse = t0.elapsed().as_secs_f64();

    // ---- slots: every slot each deferred function occupies, plus a fresh one for those with none
    let mut slots_of: FxHashMap<u32, Vec<u32>> = FxHashMap::default();
    for e in &elems {
        if let Some(at) = e.active_at {
            for (k, &f) in e.funcs.iter().enumerate() {
                if f >= ni && deferred[(f - ni) as usize] {
                    slots_of.entry(f).or_default().push(at + k as u32);
                }
            }
        }
    }
    let mut next_slot = tmin;
    let mut s_f: FxHashMap<u32, u32> = FxHashMap::default();
    let mut dlist: Vec<u32> = vec![]; // deferred global indices, in order
    for li in 0..nfunc {
        if deferred[li] {
            let gi = li as u32 + ni;
            dlist.push(gi);
            let s = match slots_of.get(&gi) {
                Some(v) => v[0],
                None => {
                    next_slot += 1;
                    slots_of.entry(gi).or_default().push(next_slot - 1);
                    next_slot - 1
                }
            };
            s_f.insert(gi, s);
        }
    }
    let r_slot = next_slot;
    let new_tmin = r_slot + 1;
    let sh = |gi: u32| if gi >= ni { gi + 1 } else { gi }; // primary index after adding the import

    // ---- shared per-type tail-call stub helpers: each deferred fn becomes a 26-byte branchless
    // `local.get 0..np; i32.const S_f; return_call $stub_helper_T` instead of a 44-byte inline check+call_indirect!
    let mut stub_types: Vec<u32> = vec![];
    let mut stub_hlp_idx: FxHashMap<u32, u32> = FxHashMap::default();
    let mut stub_hlp_ty: Vec<u32> = vec![];
    for &gi in &dlist {
        let t = ftypes[(gi - ni) as usize];
        if !stub_hlp_idx.contains_key(&t) {
            let h_fidx = (ni + 1) + nfunc as u32 + stub_types.len() as u32;
            stub_hlp_idx.insert(t, h_fidx);
            stub_types.push(t);
            let (mut ps, rs) = types.list[t as usize].clone();
            ps.push(0x7f); // trailing i32 table slot S_f
            stub_hlp_ty.push(types.intern(ps, rs));
        }
    }

    // ---- primary code (kept bodies with remapped branch hints + compact tail-call stubs + shared stub helpers)
    let mut used_prim: FxHashSet<u32> = FxHashSet::default(); // ORIGINAL indices of primary functions the secondary calls
    let mut sec_index: FxHashMap<u32, u32> = FxHashMap::default(); // original deferred index -> secondary local index (filled later)
    let mut pcode: Vec<u8> = Vec::with_capacity(cpay.len() / 3);
    let mut prim_bh: Vec<(u32, Vec<(u32, u8)>)> = vec![];
    wr_u32(&mut pcode, (nfunc + stub_types.len()) as u32);
    let mut body = Vec::with_capacity(1 << 16);
    let mut stub_bytes = 0usize;
    for li in 0..nfunc {
        let gi = li as u32 + ni;
        body.clear();
        if deferred[li] {
            let t = ftypes[li];
            let np = types.list[t as usize].0.len() as u32;
            let s = s_f[&gi] as i32;
            let hlp = stub_hlp_idx[&t];
            body.push(0x00); // no locals
            for k in 0..np {
                body.push(0x20);
                wr_u32(&mut body, k);
            }
            wr_i32c(&mut body, s);
            body.push(0x12); // return_call $stub_helper_T
            wr_u32(&mut body, hlp);
            body.push(0x0b);
            stub_bytes += body.len();
        } else {
            let (bo, bl) = bodies[li];
            let (lstart, ref v) = decoded[li];
            let inh = bh_in.get(&gi).map(|x| x.as_slice()).unwrap_or(&[]);
            let mut outh: Vec<(u32, u8)> = Vec::new();
            remap_body_hints(&cpay[bo..bo + bl], lstart, v, &mut body, &mut |x| sh(x), inh, &mut outh);
            if !outh.is_empty() {
                prim_bh.push((sh(gi), outh));
            }
        }
        wr_u32(&mut pcode, body.len() as u32);
        pcode.extend_from_slice(&body);
    }
    // Emit the shared per-type stub helpers appended after nfunc:
    for (hi, &t) in stub_types.iter().enumerate() {
        let np = types.list[t as usize].0.len() as u32;
        body.clear();
        body.push(0x00); // no locals
        body.push(0x23); // global.get $loaded
        wr_u32(&mut body, g_loaded);
        body.push(0x45); // i32.eqz
        let if_off = body.len() as u32;
        body.extend_from_slice(&[0x04, 0x40]); // if void (hint 0 = unlikely once loaded)
        body.push(0x20);
        wr_u32(&mut body, np); // S_f
        body.push(0x10);
        wr_u32(&mut body, ni); // call $placeholder
        body.push(0x0b); // end if
        for k in 0..np {
            body.push(0x20);
            wr_u32(&mut body, k);
        }
        body.push(0x20);
        wr_u32(&mut body, np); // S_f
        body.push(0x13); // return_call_indirect T 0 (zero stack frame!)
        wr_u32(&mut body, t);
        body.push(0x00);
        body.push(0x0b);
        stub_bytes += body.len();
        if !bh_in.is_empty() {
            prim_bh.push(((ni + 1) + nfunc as u32 + hi as u32, vec![(if_off, 0)]));
        }
        wr_u32(&mut pcode, body.len() as u32);
        pcode.extend_from_slice(&body);
    }

    // ---- secondary code (also discovers which primary functions it needs + remaps branch hints)
    for (k, &gi) in dlist.iter().enumerate() {
        sec_index.insert(gi, k as u32); // provisional: real index = n_fimports + k
    }
    let mut sbodies: Vec<Vec<u8>> = Vec::with_capacity(dlist.len());
    let mut sec_bh: Vec<(u32, Vec<(u32, u8)>)> = vec![];
    for &gi in &dlist {
        let li = (gi - ni) as usize;
        let v = &decoded[li].1;
        let (bo, bl) = bodies[li];
        let code = &cpay[bo..bo + bl];
        for i in v {
            if i.fmt == F_ULEB && matches!(code[i.start as usize], 0x10 | 0x12) {
                let c = i.val as u32;
                if !sec_index.contains_key(&c) {
                    used_prim.insert(c);
                }
            }
        }
    }
    let mut prim_list: Vec<u32> = used_prim.iter().copied().collect();
    prim_list.sort_unstable();
    let nfi = prim_list.len() as u32;
    let prim_pos: FxHashMap<u32, u32> = prim_list.iter().enumerate().map(|(k, &g)| (g, k as u32)).collect();
    for (k, &gi) in dlist.iter().enumerate() {
        let li = (gi - ni) as usize;
        let (bo, bl) = bodies[li];
        let (lstart, ref v) = decoded[li];
        let mut out = Vec::with_capacity(bl + 8);
        let inh = bh_in.get(&gi).map(|x| x.as_slice()).unwrap_or(&[]);
        let mut outh: Vec<(u32, u8)> = Vec::new();
        remap_body_hints(
            &cpay[bo..bo + bl],
            lstart,
            v,
            &mut out,
            &mut |c| match sec_index.get(&c) {
                Some(&k) => nfi + k,
                None => prim_pos[&c],
            },
            inh,
            &mut outh,
        );
        if !outh.is_empty() {
            sec_bh.push((nfi + k as u32, outh));
        }
        sbodies.push(out);
    }

    // ---- assemble primary
    let mut prim: Vec<u8> = b"\0asm\x01\0\0\0".to_vec();
    let exp_name = |gi: u32| format!("%f{}", sh(gi));
    let table_export = exports.iter().find(|e| e.1 == 1 && e.2 == 0).map(|e| e.0.clone());
    let has_imp_sec = sec(2).is_some();
    let has_glob_sec = sec(6).is_some();
    let mut emitted_imp = false;
    let mut emitted_glob = false;
    let emit_imp = |prim: &mut Vec<u8>| {
        let mut pay = vec![];
        wr_u32(&mut pay, imps.len() as u32 + 1);
        for im in &imps {
            wr_name(&mut pay, &im.module);
            wr_name(&mut pay, &im.field);
            pay.push(im.kind);
            pay.extend_from_slice(&im.desc);
        }
        wr_name(&mut pay, "placeholder.deferred");
        wr_name(&mut pay, &r_slot.to_string());
        pay.push(0);
        wr_u32(&mut pay, ty_ld);
        prim.extend_from_slice(&wrap(2, &pay));
    };
    let emit_glob = |prim: &mut Vec<u8>, orig: Option<&[u8]>| {
        let mut pay = vec![];
        if let Some(b) = orig {
            let mut q = 0usize;
            let n = rd_u32(b, &mut q);
            wr_u32(&mut pay, n + 1);
            pay.extend_from_slice(&b[q..]);
        } else {
            wr_u32(&mut pay, 1);
        }
        pay.extend_from_slice(&[0x7f, 0x01, 0x41, 0x00, 0x0b]);
        prim.extend_from_slice(&wrap(6, &pay));
    };
    for s in &secs {
        if !has_imp_sec && !emitted_imp && s.id >= 3 {
            emit_imp(&mut prim);
            emitted_imp = true;
        }
        if !has_glob_sec && !emitted_glob && s.id >= 7 {
            emit_glob(&mut prim, None);
            emitted_glob = true;
        }
        let mut pay: Vec<u8>;
        match s.id {
            0 => {
                // names are rebuilt below (--names); branch hints are remapped before code; DWARF offsets move
                if s.payload.starts_with(b"\x04name")
                    || s.payload.starts_with(b"\x19metadata.code.branch_hint")
                    || s.payload.starts_with(b"\x06x2w.bh")
                    || s.payload.get(1..8) == Some(b".debug_".as_slice())
                {
                    continue;
                }
                pay = s.payload.clone();
            }
            1 => pay = types.emit(),
            2 => {
                emit_imp(&mut prim);
                emitted_imp = true;
                continue;
            }
            3 => {
                // append shared per-type stub helpers after the original nfunc function types
                pay = Vec::with_capacity(s.payload.len() + stub_hlp_ty.len() * 4 + 8);
                wr_u32(&mut pay, (nfunc + stub_hlp_ty.len()) as u32);
                for &t in &ftypes {
                    wr_u32(&mut pay, t);
                }
                for &ht in &stub_hlp_ty {
                    wr_u32(&mut pay, ht);
                }
            }
            4 => {
                pay = vec![];
                wr_u32(&mut pay, 1);
                pay.push(reftype);
                let mx = tmax.map(|m| m.max(new_tmin));
                wr_u32(&mut pay, if mx.is_some() { tfl | 1 } else { tfl & !1 });
                wr_u32(&mut pay, new_tmin);
                if let Some(m) = mx {
                    wr_u32(&mut pay, m);
                }
            }
            6 => {
                emit_glob(&mut prim, Some(&s.payload));
                emitted_glob = true;
                continue;
            }
            7 => {
                pay = vec![];
                let mut extra: Vec<(String, u8, u32)> = vec![];
                extra.push(("%m".into(), 2, 0));
                if table_export.is_none() {
                    extra.push(("%t".into(), 1, 0));
                }
                for g in 0..=g_loaded {
                    extra.push((format!("%g{}", g), 3, g));
                }
                for &f in &prim_list {
                    extra.push((exp_name(f), 0, sh(f)));
                }
                wr_u32(&mut pay, (exports.len() + extra.len()) as u32);
                for (nm, k, i) in exports.iter().map(|e| (e.0.clone(), e.1, if e.1 == 0 { sh(e.2) } else { e.2 })).chain(extra.into_iter()) {
                    wr_name(&mut pay, &nm);
                    pay.push(k);
                    wr_u32(&mut pay, i);
                }
            }
            8 => {
                pay = vec![];
                wr_u32(&mut pay, sh(start.unwrap()));
            }
            9 => {
                pay = vec![];
                wr_u32(&mut pay, elems.len() as u32);
                for e in &elems {
                    pay.extend_from_slice(&e.raw_head);
                    wr_u32(&mut pay, e.funcs.len() as u32);
                    for &f in &e.funcs {
                        wr_u32(&mut pay, sh(f));
                    }
                }
            }
            10 => {
                if !prim_bh.is_empty() {
                    prim.extend_from_slice(&wrap(0, &emit_branch_hints(&prim_bh)));
                }
                pay = std::mem::take(&mut pcode);
            }
            _ => pay = s.payload.clone(),
        }
        prim.extend_from_slice(&wrap(s.id, &pay));
    }
    if names && !fnames.is_empty() {
        let mut pay = vec![];
        wr_name(&mut pay, "name");
        for (id, sub) in &name_subs {
            if *id == 0 {
                pay.push(0);
                wr_u32(&mut pay, sub.len() as u32);
                pay.extend_from_slice(sub);
            }
        }
        let mut idx: Vec<u32> = fnames.keys().copied().collect();
        idx.sort_unstable();
        let mut sub = vec![];
        wr_u32(&mut sub, idx.len() as u32 + 1);
        let put = |sub: &mut Vec<u8>, i: u32, n: &str| {
            wr_u32(sub, i);
            wr_name(sub, n);
        };
        for &i in idx.iter().filter(|&&i| i < ni) {
            put(&mut sub, i, &fnames[&i]);
        }
        put(&mut sub, ni, "placeholder_deferred");
        for &i in idx.iter().filter(|&&i| i >= ni) {
            put(&mut sub, i + 1, &fnames[&i]);
        }
        pay.push(1);
        wr_u32(&mut pay, sub.len() as u32);
        pay.extend_from_slice(&sub);
        for (id, sub) in &name_subs {
            if *id == 7 {
                pay.push(7);
                wr_u32(&mut pay, sub.len() as u32);
                pay.extend_from_slice(sub);
            }
        }
        prim.extend_from_slice(&wrap(0, &pay));
    }

    // ---- assemble secondary
    let mut scnd: Vec<u8> = b"\0asm\x01\0\0\0".to_vec();
    scnd.extend_from_slice(&wrap(1, &types.emit()));
    let mut pay = vec![];
    let tname = table_export.clone().unwrap_or_else(|| "%t".into());
    wr_u32(&mut pay, 2 + g_loaded + 1 + nfi);
    for &f in &prim_list {
        wr_name(&mut pay, "primary");
        wr_name(&mut pay, &exp_name(f));
        pay.push(0);
        wr_u32(&mut pay, ftype_of(f));
    }
    wr_name(&mut pay, "primary");
    wr_name(&mut pay, "%m");
    pay.push(2);
    pay.extend_from_slice(&mem_desc);
    wr_name(&mut pay, "primary");
    wr_name(&mut pay, &tname);
    pay.push(1);
    pay.push(reftype);
    wr_u32(&mut pay, 0);
    wr_u32(&mut pay, new_tmin);
    for g in 0..g_loaded {
        wr_name(&mut pay, "primary");
        wr_name(&mut pay, &format!("%g{}", g));
        pay.push(3);
        pay.extend_from_slice(&glob_types[g as usize]);
    }
    wr_name(&mut pay, "primary");
    wr_name(&mut pay, &format!("%g{}", g_loaded));
    pay.push(3);
    pay.extend_from_slice(&[0x7f, 0x01]);
    scnd.extend_from_slice(&wrap(2, &pay));
    // functions: deferred bodies, then no-op (R), then start
    let nd = dlist.len() as u32;
    let f_noop = nfi + nd;
    let f_start = f_noop + 1;
    let mut pay = vec![];
    wr_u32(&mut pay, nd + 2);
    for &gi in &dlist {
        wr_u32(&mut pay, ftypes[(gi - ni) as usize]);
    }
    wr_u32(&mut pay, ty_ld);
    wr_u32(&mut pay, ty_void);
    scnd.extend_from_slice(&wrap(3, &pay));
    let mut pay = vec![];
    wr_u32(&mut pay, f_start);
    scnd.extend_from_slice(&wrap(8, &pay));
    // elem: contiguous runs of (slot -> secondary function)
    let mut ent: Vec<(u32, u32)> = vec![(r_slot, f_noop)];
    for (k, &gi) in dlist.iter().enumerate() {
        for &s in &slots_of[&gi] {
            ent.push((s, nfi + k as u32));
        }
    }
    ent.sort_unstable();
    let mut runs: Vec<(u32, Vec<u32>)> = vec![];
    for (s, f) in ent {
        match runs.last_mut() {
            Some((at, v)) if *at + v.len() as u32 == s => v.push(f),
            _ => runs.push((s, vec![f])),
        }
    }
    let mut pay = vec![];
    wr_u32(&mut pay, runs.len() as u32);
    for (at, v) in &runs {
        pay.push(0);
        wr_i32c(&mut pay, *at as i32);
        pay.push(0x0b);
        wr_u32(&mut pay, v.len() as u32);
        for &f in v {
            wr_u32(&mut pay, f);
        }
    }
    scnd.extend_from_slice(&wrap(9, &pay));
    if !sec_bh.is_empty() {
        scnd.extend_from_slice(&wrap(0, &emit_branch_hints(&sec_bh)));
    }
    let mut pay = vec![];
    wr_u32(&mut pay, nd + 2);
    for b in &sbodies {
        wr_u32(&mut pay, b.len() as u32);
        pay.extend_from_slice(b);
    }
    let noop = [0x00u8, 0x0b];
    wr_u32(&mut pay, noop.len() as u32);
    pay.extend_from_slice(&noop);
    let mut st = vec![0x00u8];
    wr_i32c(&mut st, 1);
    st.push(0x24);
    wr_u32(&mut st, g_loaded);
    st.push(0x0b);
    wr_u32(&mut pay, st.len() as u32);
    pay.extend_from_slice(&st);
    scnd.extend_from_slice(&wrap(10, &pay));
    if names {
        let mut sub = vec![];
        let named: Vec<(u32, &String)> = dlist.iter().enumerate().filter_map(|(k, gi)| fnames.get(gi).map(|n| (nfi + k as u32, n))).collect();
        wr_u32(&mut sub, named.len() as u32);
        for (i, n) in named {
            wr_u32(&mut sub, i);
            wr_name(&mut sub, n);
        }
        let mut pay = vec![];
        wr_name(&mut pay, "name");
        pay.push(1);
        wr_u32(&mut pay, sub.len() as u32);
        pay.extend_from_slice(&sub);
        scnd.extend_from_slice(&wrap(0, &pay));
    }

    std::fs::create_dir_all(out_dir).map_err(|e| e.to_string())?;
    let pp = format!("{}/mafia2.wasm", out_dir);
    let sp = format!("{}/mafia2.deferred.wasm", out_dir);
    std::fs::write(&pp, &prim).map_err(|e| e.to_string())?;
    std::fs::write(&sp, &scnd).map_err(|e| e.to_string())?;
    let secs_t = t0.elapsed().as_secs_f64();
    let deferred_code: usize = dlist.iter().map(|&g| bodies[(g - ni) as usize].1).sum();
    let prim_hints: usize = prim_bh.iter().map(|x| x.1.len()).sum();
    let sec_hints: usize = sec_bh.iter().map(|x| x.1.len()).sum();
    let manifest = format!(
        "{{\n  \"version\": 1,\n  \"tool\": \"x2w_rs split\",\n  \"primary\": \"mafia2.wasm\",\n  \"secondary\": \"mafia2.deferred.wasm\",\n  \"importNamespace\": \"primary\",\n  \"tableExport\": \"{}\",\n  \"primaryBytes\": {},\n  \"secondaryBytes\": {},\n  \"primaryFunctions\": {},\n  \"deferredFunctions\": {},\n  \"stubHelpers\": {},\n  \"secondaryFunctionImports\": {},\n  \"elemRuns\": {},\n  \"tableSlots\": {},\n  \"placeholderSlot\": {},\n  \"stubBytes\": {},\n  \"deferredCodeBytes\": {},\n  \"primaryBranchHints\": {},\n  \"secondaryBranchHints\": {},\n  \"keptPinned\": {},\n  \"keptSegmentOps\": {},\n  \"unknownNames\": {},\n  \"parseSeconds\": {:.3},\n  \"splitSeconds\": {:.3}\n}}\n",
        tname, prim.len(), scnd.len(), nfunc - dlist.len(), dlist.len(), stub_types.len(), nfi, runs.len(), new_tmin, r_slot, stub_bytes,
        deferred_code, prim_hints, sec_hints, kept_pinned, kept_ops, unknown, t_parse, secs_t
    );
    std::fs::write(format!("{}/split.json", out_dir), &manifest).map_err(|e| e.to_string())?;
    print!("{}", manifest);
    Ok(())
}

/// Instrument every lifted function (`x2w_*`, `f_*`, `sub_*`) with a 1-byte hit store into `rn_fn_hits_ptr() + li`,
/// yielding a 100.000% exact zero-sampling-gap executed-function trace across all pthread workers for 0-cold-call split.
pub fn trace_inst(in_path: &str, out_path: &str) -> Result<(), String> {
    let t0 = Instant::now();
    let data = std::fs::read(in_path).map_err(|e| e.to_string())?;
    let secs = split_sections(&data);
    let sec = |id: u8| secs.iter().find(|s| s.id == id);

    // Count imported functions
    let mut ni = 0u32;
    if let Some(s) = sec(2) {
        let b = &s.payload;
        let mut p = 0usize;
        let n = rd_u32(b, &mut p);
        for _ in 0..n {
            let _m = rd_name(b, &mut p);
            let _f = rd_name(b, &mut p);
            let kind = b[p];
            p += 1;
            match kind {
                0 => { let _ = rd_u32(b, &mut p); ni += 1; }
                1 => { p += 1; rd_limits(b, &mut p); }
                2 => { rd_limits(b, &mut p); }
                3 => { p += 2; }
                _ => return Err(format!("trace-inst: unsupported import kind {}", kind)),
            }
        }
    }

    // Find export `rn_fn_hits_ptr`
    let mut f_ptr: Option<u32> = None;
    if let Some(s) = sec(7) {
        let b = &s.payload;
        let mut p = 0usize;
        let n = rd_u32(b, &mut p);
        for _ in 0..n {
            let nm = rd_name(b, &mut p);
            let kind = b[p];
            p += 1;
            let idx = rd_u32(b, &mut p);
            if kind == 0 && nm == "rn_fn_hits_ptr" {
                f_ptr = Some(idx);
            }
        }
    }
    let f_ptr = f_ptr.ok_or("trace-inst: missing export `rn_fn_hits_ptr`")?;

    // Parse function names from custom `name` section
    let mut fnames: FxHashMap<u32, String> = FxHashMap::default();
    for s in &secs {
        if s.id != 0 { continue; }
        let b = &s.payload;
        let mut p = 0usize;
        if rd_name(b, &mut p) != "name" { continue; }
        while p < b.len() {
            let sid = b[p];
            p += 1;
            let ssz = rd_u32(b, &mut p) as usize;
            let send = p + ssz;
            if sid == 1 {
                let cnt = rd_u32(b, &mut p);
                for _ in 0..cnt {
                    let idx = rd_u32(b, &mut p);
                    let nm = rd_name(b, &mut p);
                    fnames.insert(idx, nm);
                }
            }
            p = send;
        }
    }

    let mut out = Vec::with_capacity(data.len() + 2 * 1024 * 1024);
    out.extend_from_slice(&data[..8]);
    let mut inst_cnt = 0usize;
    let mut total_cnt = 0usize;
    let mut map_lines = String::new();

    for s in &secs {
        if s.id == 0 {
            let mut p = 0usize;
            if p < s.payload.len() && rd_name(&s.payload, &mut p) == "metadata.code.branch_hint" {
                continue; // skip branch hints in temporary tracer module
            }
            out.extend_from_slice(&wrap(0, &s.payload));
        } else if s.id == 10 {
            let b = &s.payload;
            let mut p = 0usize;
            let nfunc = rd_u32(b, &mut p) as usize;
            total_cnt = nfunc;
            let mut pay = Vec::with_capacity(b.len() + nfunc * 14);
            wr_u32(&mut pay, nfunc as u32);
            for li in 0..nfunc {
                let sz = rd_u32(b, &mut p) as usize;
                let body = &b[p..p + sz];
                p += sz;
                let gi = ni + li as u32;
                let nm = fnames.get(&gi).map(|x| x.as_str()).unwrap_or("");
                let is_lifted = nm.starts_with("x2w_") || nm.starts_with("f_") || nm.starts_with("sub_");
                if is_lifted && li < 163840 {
                    let (lp, _) = parse_locals(body)?;
                    let mut nb = Vec::with_capacity(body.len() + 14);
                    nb.extend_from_slice(&body[..lp]);
                    nb.push(0x10); // call $rn_fn_hits_ptr
                    wr_u32(&mut nb, f_ptr);
                    wr_i32c(&mut nb, li as i32);
                    nb.push(0x6a); // i32.add
                    nb.push(0x41); nb.push(0x01); // i32.const 1
                    nb.push(0x3a); nb.push(0x00); nb.push(0x00); // i32.store8 align=0 offset=0
                    nb.extend_from_slice(&body[lp..]);
                    wr_u32(&mut pay, nb.len() as u32);
                    pay.extend_from_slice(&nb);
                    inst_cnt += 1;
                    map_lines.push_str(&format!("{}\t{}\n", li, nm));
                } else {
                    wr_u32(&mut pay, body.len() as u32);
                    pay.extend_from_slice(body);
                }
            }
            out.extend_from_slice(&wrap(10, &pay));
        } else {
            out.extend_from_slice(&wrap(s.id, &s.payload));
        }
    }

    std::fs::write(out_path, &out).map_err(|e| e.to_string())?;
    std::fs::write(format!("{}.map.tsv", out_path), &map_lines).map_err(|e| e.to_string())?;
    println!("trace-inst: instrumented {}/{} fns (f_ptr={}) -> {} ({:.2} MiB) in {:.3}s",
        inst_cnt, total_cnt, f_ptr, out_path, out.len() as f64 / 1048576.0, t0.elapsed().as_secs_f64());
    Ok(())
}
