//! x2w_rs: direct x86-32 -> binary wasm AOT compiler (Rust port of tools/recomp/x86_to_wasm.py + x2w_obj.py).
//!
//!   x2w_rs census [--exe PE] [--tsv TSV] [--jobs N] [--chunks C] [--limit N] [--out census.json]
//!   x2w_rs emit [--exe PE] [--tsv TSV] --funcs a,b|file|all [--closure N] --out m.wasm [--bench] [--report r.json] [--jobs N]
//!   x2w_rs obj [--exe PE] [--tsv TSV] --funcs a,b|file|all [--cfuncs c,d|file] [--base 0xf9ff0000] --out x.o [--report r.json] [--jobs N]
//!   x2w_rs batch --pe-dir DIR --tsv-dir DIR --out-dir DIR [--mode obj|emit|census] [--base 0x0] [--guest-end 0x60000000] [--jobs N]
//! Paths: RN_EXE (default <main checkout>/.downloads/gog/game/pc/mafia2.exe), RN_TSV (census/fn/gog/mafia2_functions.tsv).
mod fc;
mod fold;
mod front;
mod inline;
mod module;
mod obj;
mod oracle;
mod split;
mod sse;
mod wasm;
mod x87;

use module::*;
use std::time::Instant;

fn root() -> std::path::PathBuf {
    let p = std::path::Path::new(env!("CARGO_MANIFEST_DIR"));
    p.parent().unwrap().parent().unwrap().parent().unwrap().to_path_buf()
}

fn main_checkout(root: &std::path::Path) -> std::path::PathBuf {
    let g = root.join(".git");
    if g.is_file() {
        let s = std::fs::read_to_string(&g).unwrap();
        let d = s.splitn(2, ':').nth(1).unwrap().trim().to_string();
        let p = std::path::Path::new(&d);
        return p.parent().unwrap().parent().unwrap().parent().unwrap().to_path_buf();
    }
    root.to_path_buf()
}

fn arg(args: &[String], k: &str) -> Option<String> {
    args.iter().position(|a| a == k).and_then(|i| args.get(i + 1).cloned())
}
fn flag(args: &[String], k: &str) -> bool {
    args.iter().any(|a| a == k)
}

fn read_list(s: &str, im: &front::Image) -> Vec<u32> {
    if s.is_empty() {
        return vec![];
    }
    if s == "all" {
        let mut v: Vec<u32> = im.funcs.keys().copied().collect();
        v.sort_unstable();
        return v;
    }
    let txt = if std::path::Path::new(s).exists() { std::fs::read_to_string(s).unwrap() } else { s.replace(',', " ") };
    txt.split_whitespace().map(|x| u32::from_str_radix(x.trim_start_matches("0x"), 16).expect("hex address")).collect()
}

fn read_hex_set(s: &str) -> rustc_hash::FxHashSet<u32> {
    if s.is_empty() {
        return Default::default();
    }
    let txt = if std::path::Path::new(s).exists() { std::fs::read_to_string(s).unwrap() } else { s.replace(',', " ") };
    txt.split_whitespace()
        .filter(|x| !x.starts_with('#'))
        .map(|x| u32::from_str_radix(x.trim_start_matches("0x").trim_start_matches("0X"), 16).expect("hex address"))
        .collect()
}

fn read_ic_profile(path: &str) -> rustc_hash::FxHashMap<u32, Vec<u32>> {
    let mut map: rustc_hash::FxHashMap<u32, Vec<u32>> = Default::default();
    if path.is_empty() {
        return map;
    }
    let Ok(txt) = std::fs::read_to_string(path) else {
        return map;
    };
    for line in txt.lines() {
        let l = line.trim();
        if l.is_empty() || l.starts_with('#') {
            continue;
        }
        let toks: Vec<&str> = l.split_whitespace().collect();
        if toks.len() < 2 {
            continue;
        }
        let Ok(site) = u32::from_str_radix(toks[0].trim_start_matches("0x").trim_start_matches("0X"), 16) else {
            continue;
        };
        let tgts: Vec<u32> = toks[1..]
            .iter()
            .take(2)
            .filter_map(|t| u32::from_str_radix(t.trim_start_matches("0x").trim_start_matches("0X"), 16).ok())
            .collect();
        if !tgts.is_empty() {
            map.insert(site, tgts);
        }
    }
    map
}

/// The 10 GOG game images (mafia2.exe + 9 PhysX/APEX DLLs; NEVER Galaxy.dll or common.dll).
const GOG_10_IMAGES: &[(&str, &str)] = &[
    ("mafia2.exe", "mafia2_functions.tsv"),
    ("PhysXCore.dll", "PhysXCore_functions.tsv"),
    ("PhysXLoader.dll", "PhysXLoader_functions.tsv"),
    ("NxCooking.dll", "NxCooking_functions.tsv"),
    ("APEX_release.dll", "APEX_release_functions.tsv"),
    ("APEX_Clothing.dll", "APEX_Clothing_functions.tsv"),
    ("APEX_Destructible.dll", "APEX_Destructible_functions.tsv"),
    ("APEX_Emitter.dll", "APEX_Emitter_functions.tsv"),
    ("APEX_IOFX.dll", "APEX_IOFX_functions.tsv"),
    ("APEX_Particles.dll", "APEX_Particles_functions.tsv"),
];

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let cmd = args.get(1).cloned().unwrap_or_default();
    let r = root();
    let jobs: usize = arg(&args, "--jobs").or_else(|| arg(&args, "-j")).map(|s| s.parse().unwrap()).unwrap_or(0);
    let observe = cmd == "emit" && flag(&args, "--observe");
    let turbo = TurboOpts {
        observe,
        use_eh: !flag(&args, "--no-eh"),
        persite_icall: !flag(&args, "--no-persite-icall"),
        slim_abi: !observe && !flag(&args, "--no-slim-abi"),
        branch_hints: !flag(&args, "--no-branch-hints"),
        inline_max: if flag(&args, "--inline") { arg(&args, "--inline-max").map(|s| s.parse().unwrap()).unwrap_or(24) } else { 0 },
        intrinsics: flag(&args, "--intrinsics"),
        superopt: flag(&args, "--superopt"),
        fast_nan: flag(&args, "--fast-nan"),
        base_override: arg(&args, "--base").map(|s| u32::from_str_radix(s.trim_start_matches("0x").trim_start_matches("0X"), 16).expect("hex base")),
    };
    if let Some(f) = arg(&args, "--hot-tab") {
        // one hex VA per line (# comments allowed): the lifted functions that keep a function-table slot
        let t = std::fs::read_to_string(&f).unwrap_or_else(|e| panic!("--hot-tab {f}: {e}"));
        let h = t.lines().filter_map(|l| l.split('#').next()).filter_map(|l| l.split_whitespace().next())
            .map(|v| u32::from_str_radix(v.trim_start_matches("0x").trim_start_matches("0X"), 16).expect("hex va in --hot-tab"));
        obj::HOT_TAB.set(h.collect()).unwrap();
    }
    if flag(&args, "--nan-trace") {
        fc::NAN_TRACE.store(true, std::sync::atomic::Ordering::Relaxed);
    }
    if let Some(v) = arg(&args, "--x87-sigs") {
        // va:pops:pushes,... (tools/recomp/patches.py X87_SIGS)
        let m = v.split(',').filter(|t| !t.is_empty()).map(|t| {
            let f: Vec<&str> = t.split(':').collect();
            (u32::from_str_radix(f[0].trim_start_matches("0x"), 16).expect("hex va"), (f[1].parse().unwrap(), f[2].parse().unwrap()))
        });
        fc::X87_SEEDS.set(m.collect()).unwrap();
    }
    if let Some(e) = arg(&args, "--guest-end") {
        let e = u32::from_str_radix(e.trim_start_matches("0x").trim_start_matches("0X"), 16).expect("hex guest end");
        fc::GUEST_END.store(e, std::sync::atomic::Ordering::Relaxed);
    }
    if cmd == "batch" {
        let pe_dir = arg(&args, "--pe-dir").unwrap_or_else(|| main_checkout(&r).join("build/gog/img").to_string_lossy().into());
        let tsv_dir = arg(&args, "--tsv-dir").unwrap_or_else(|| r.join("census/fn/gog").to_string_lossy().into());
        let out_dir = arg(&args, "--out-dir").expect("--out-dir");
        let mode = arg(&args, "--mode").unwrap_or_else(|| "obj".into());
        let base = u32::from_str_radix(arg(&args, "--base").unwrap_or("0x0".into()).trim_start_matches("0x"), 16).unwrap();
        let c_only_all = read_hex_set(&arg(&args, "--c-only").unwrap_or_default());
        let mid_hooks_all = read_hex_set(&arg(&args, "--mid-hooks").unwrap_or_default());
        let ic_profile = std::sync::Arc::new(read_ic_profile(&arg(&args, "--ic-profile").unwrap_or_default()));
        let check_spin = !flag(&args, "--no-spin-check");
        std::fs::create_dir_all(&out_dir).unwrap();
        let t_all = Instant::now();
        let nth = threads(jobs);
        let mut tot_fns = 0usize;
        let mut tot_ok = 0usize;
        let mut tot_ins_ok = 0usize;
        let mut tot_ins_all = 0usize;
        let mut tot_bytes = 0usize;
        let mut tot_code = 0usize;
        let mut tot_inlined = 0u64;
        let mut tot_snippets = 0usize;
        let mut tot_intr = 0usize;
        let mut tot_no_sse = 0usize;
        let mut rows = vec![];
        let mut fb_rows = vec![];
        let unified_ht = mode == "obj" && !flag(&args, "--no-unified-ht");
        // Pre-count total entries across all 10 images so every image uses the same unified ht_bits.
        let unified_ht_bits = if unified_ht {
            let mut n_all = 0usize;
            for &(pe_name, tsv_name) in GOG_10_IMAGES {
                let stem = pe_name.rsplit_once('.').map(|x| x.0).unwrap_or(pe_name);
                let mut fns: rustc_hash::FxHashSet<u32> = Default::default();
                for p in [
                    Some(std::path::Path::new(&tsv_dir).join(tsv_name)),
                    Some(std::path::Path::new(&tsv_dir).join(format!("{}_late.tsv", stem))).filter(|p| p.is_file()),
                ]
                .into_iter()
                .flatten()
                {
                    if let Ok(txt) = std::fs::read_to_string(&p) {
                        for line in txt.lines() {
                            let l = line.trim();
                            if l.is_empty() || l.starts_with('#') {
                                continue;
                            }
                            if let Some(tok) = l.split('\t').next() {
                                if let Ok(va) = u32::from_str_radix(tok.trim_start_matches("0x").trim_start_matches("0X"), 16) {
                                    fns.insert(va);
                                }
                            }
                        }
                    }
                }
                n_all += fns.len();
            }
            if turbo.persite_icall { hash_bits_4x(n_all) } else { hash_bits(n_all) }
        } else {
            0
        };
        for (img_idx, &(pe_name, tsv_name)) in GOG_10_IMAGES.iter().enumerate() {
            let pe_path = std::path::Path::new(&pe_dir).join(pe_name);
            let tsv_path = std::path::Path::new(&tsv_dir).join(tsv_name);
            let stem = pe_name.rsplit_once('.').map(|x| x.0).unwrap_or(pe_name);
            let extra_tsv = {
                let p = std::path::Path::new(&tsv_dir).join(format!("{}_late.tsv", stem));
                if p.is_file() { Some(p.to_string_lossy().into_owned()) } else { None }
            };
            let t0 = Instant::now();
            let im = front::Image::load_with_extra(&pe_path.to_string_lossy(), &tsv_path.to_string_lossy(), extra_tsv.as_deref());
            let mut entries: Vec<u32> = im.funcs.keys().copied().collect();
            entries.sort_unstable();
            let mut fallbacks_img: Vec<u32> = vec![];
            let mut img_inlined = 0u64;
            let mut img_snippets = 0usize;
            let mut img_intr = 0usize;
            let mut img_no_sse = 0usize;
            let (ok, ins_ok, ins_all, out_bytes, code_bytes) = match mode.as_str() {
                "census" => {
                    let outs = par_compile(&im, &fc::ModCfg::census(), &entries, nth, if nth == 1 { 1 } else { 80 }, false);
                    let ok = outs.iter().filter(|o| o.ok.is_ok()).count();
                    let io: usize = outs.iter().filter(|o| o.ok.is_ok()).map(|o| o.ninsn).sum();
                    let ia: usize = outs.iter().map(|o| o.ninsn).sum();
                    let cb: usize = outs.iter().filter(|o| o.ok.is_ok()).map(|o| o.body.len()).sum();
                    (ok, io, ia, cb, cb)
                }
                "emit" => {
                    let b = build_standalone(&im, &entries, false, nth, turbo);
                    let out_path = std::path::Path::new(&out_dir).join(format!("{}.wasm", stem));
                    std::fs::write(&out_path, &b.wasm).unwrap();
                    let ok = b.outs.iter().filter(|o| o.ok.is_ok()).count();
                    let io: usize = b.outs.iter().filter(|o| o.ok.is_ok()).map(|o| o.ninsn).sum();
                    let ia: usize = b.outs.iter().map(|o| o.ninsn).sum();
                    (ok, io, ia, b.wasm.len(), b.code_section)
                }
                _ => {
                    let role = if !unified_ht {
                        obj::SharedRole::Local
                    } else if img_idx == 0 {
                        obj::SharedRole::Owner
                    } else {
                        obj::SharedRole::Import
                    };
                    let mut o = obj::Obj::new_with_role(&entries, &[], base, role, unified_ht_bits);
                    o.set_persite_icall(turbo.persite_icall);
                    o.set_exclusions(c_only_all.clone(), mid_hooks_all.clone(), check_spin);
                    o.cfg.ic_targets = std::sync::Arc::clone(&ic_profile);
                    o.opts = turbo;
                    if flag(&args, "--forms") {
                        o.cfg.forms = Some(Default::default());
                    }
                    let (data, st) = o.build_fast(&im, nth);
                    if let Some(forms) = &o.cfg.forms {
                        let path = std::path::Path::new(&out_dir).join(format!("{stem}.forms.tsv"));
                        std::fs::write(path, forms.lock().unwrap().tsv()).unwrap();
                    }
                    let out_path = std::path::Path::new(&out_dir).join(format!("{}.o", stem));
                    std::fs::write(&out_path, &data).unwrap();
                    fallbacks_img = st.fallbacks;
                    img_inlined = st.inlined_sites;
                    img_snippets = st.snippets;
                    img_intr = st.intrinsics;
                    img_no_sse = st.no_sse_fns;
                    (st.ok, st.insns_ok, st.insns_all, st.object_bytes, st.code_bytes)
                }
            };
            let secs = t0.elapsed().as_secs_f64();
            tot_fns += entries.len();
            tot_ok += ok;
            tot_ins_ok += ins_ok;
            tot_ins_all += ins_all;
            tot_bytes += out_bytes;
            tot_code += code_bytes;
            tot_inlined += img_inlined;
            tot_snippets += img_snippets;
            tot_intr += img_intr;
            tot_no_sse += img_no_sse;
            println!(
                "{:<22} {:>6}/{:<6} ({:6.2}%)  insns {:>7}  out {:>10} B  code {:>10} B  fb {:>4}  inl {:>6}  no_sse {:>5}  {:.3}s",
                pe_name, ok, entries.len(), 100.0 * ok as f64 / entries.len().max(1) as f64, ins_ok, out_bytes, code_bytes, fallbacks_img.len(), img_inlined, img_no_sse, secs
            );
            rows.push(format!(
                "{{\"image\": {}, \"functions\": {}, \"ok\": {}, \"fallbacks\": {}, \"pct\": {:.2}, \"x86_insns_ok\": {}, \"x86_insns_all\": {}, \"out_bytes\": {}, \"code_bytes\": {}, \"inlined_sites\": {}, \"snippets\": {}, \"intrinsics\": {}, \"no_sse_fns\": {}, \"secs\": {:.4}}}",
                jstr(pe_name), entries.len(), ok, fallbacks_img.len(), 100.0 * ok as f64 / entries.len().max(1) as f64, ins_ok, ins_all, out_bytes, code_bytes, img_inlined, img_snippets, img_intr, img_no_sse, secs
            ));
            if arg(&args, "--fallbacks").is_some() {
                let all_s: Vec<String> = entries.iter().map(|a| format!("\"{:x}\"", a)).collect();
                let fb_s: Vec<String> = fallbacks_img.iter().map(|a| format!("\"{:x}\"", a)).collect();
                fb_rows.push(format!(
                    "{{\"image\": {}, \"tsv\": {}, \"extra_tsv\": {}, \"all\": [{}], \"fallbacks\": [{}]}}",
                    jstr(pe_name),
                    jstr(tsv_name),
                    extra_tsv.as_deref().map(jstr).unwrap_or_else(|| "null".into()),
                    all_s.join(","),
                    fb_s.join(",")
                ));
            }
        }
        let wall = t_all.elapsed().as_secs_f64();
        println!(
            "TOTAL (10 images)      {:>6}/{:<6} ({:6.2}%)  insns {:>7}  out {:>10} B ({:.2} MB)  code {:>10} B ({:.2} MB)  wall {:.3}s ({} threads)",
            tot_ok, tot_fns, 100.0 * tot_ok as f64 / tot_fns.max(1) as f64, tot_ins_ok, tot_bytes, tot_bytes as f64 / 1048576.0, tot_code, tot_code as f64 / 1048576.0, wall, nth
        );
        if let Some(p) = arg(&args, "--fallbacks") {
            let j = format!("{{\"wall_s\": {:.4}, \"images\": [{}]}}\n", wall, fb_rows.join(","));
            std::fs::write(p, j).unwrap();
        }
        if let Some(p) = arg(&args, "--report") {
            let j = format!(
                "{{\"mode\": {}, \"wall_s\": {:.4}, \"threads\": {}, \"persite_icall\": {}, \"inline_max\": {}, \"intrinsics\": {}, \"total_functions\": {}, \"total_ok\": {}, \"total_insns_ok\": {}, \"total_insns_all\": {}, \"total_out_bytes\": {}, \"total_code_bytes\": {}, \"total_inlined_sites\": {}, \"total_snippets\": {}, \"total_intrinsics\": {}, \"total_no_sse_fns\": {}, \"images\": [{}]}}\n",
                jstr(&mode), wall, nth, turbo.persite_icall, turbo.inline_max, turbo.intrinsics, tot_fns, tot_ok, tot_ins_ok, tot_ins_all, tot_bytes, tot_code, tot_inlined, tot_snippets, tot_intr, tot_no_sse, rows.join(", ")
            );
            std::fs::write(p, j).unwrap();
        }
        return;
    }
    if cmd == "fold" {
        let inp = arg(&args, "--in").expect("--in");
        let outp = arg(&args, "--out").expect("--out");
        if let Err(e) = fold::fold(
            &inp,
            &outp,
            arg(&args, "--report").as_deref(),
            !flag(&args, "--no-icf"),
            threads(jobs),
            flag(&args, "--branch-hints"),
        ) {
            eprintln!("fold: {}", e);
            std::process::exit(1);
        }
        return;
    }
    if cmd == "split" {
        if let Err(e) = split::split(
            &arg(&args, "--in").expect("--in"),
            &arg(&args, "--defer").expect("--defer"),
            &arg(&args, "--out-dir").expect("--out-dir"),
            flag(&args, "--names"),
        ) {
            eprintln!("split: {}", e);
            std::process::exit(1);
        }
        return;
    }
    if cmd == "trace-inst" {
        if let Err(e) = split::trace_inst(
            &arg(&args, "--in").expect("--in"),
            &arg(&args, "--out").expect("--out"),
        ) {
            eprintln!("trace-inst: {}", e);
            std::process::exit(1);
        }
        return;
    }
    let exe = arg(&args, "--exe").or_else(|| std::env::var("RN_EXE").ok()).unwrap_or_else(| | main_checkout(&r).join(".downloads/gog/game/pc/mafia2.exe").to_string_lossy().into());
    let tsv = arg(&args, "--tsv").or_else(|| std::env::var("RN_TSV").ok()).unwrap_or_else(| | r.join("census/fn/gog/mafia2_functions.tsv").to_string_lossy().into());
    let t0 = Instant::now();
    let im = front::Image::load(&exe, &tsv);
    let t_init = t0.elapsed().as_secs_f64();
    match cmd.as_str() {
        "census" => {
            let mut entries: Vec<u32> = im.funcs.keys().copied().collect();
            entries.sort_unstable();
            if let Some(l) = arg(&args, "--limit") {
                entries.truncate(l.parse().unwrap());
            }
            let nth = threads(jobs);
            let chunks: usize = arg(&args, "--chunks").map(|s| s.parse().unwrap()).unwrap_or(80); // fixed slices: the same memo layout (and result) for any thread count
            let mut cfg = fc::ModCfg::census();
            cfg.superopt = turbo.superopt;
            cfg.fast_nan = turbo.fast_nan;
            let t1 = Instant::now();
            let outs = par_compile(&im, &cfg, &entries, nth, chunks, false);
            let wall = t1.elapsed().as_secs_f64();
            let ok = outs.iter().filter(|o| o.ok.is_ok()).count();
            let approx = outs.iter().filter(|o| o.ok.is_ok() && o.approx).count();
            let ins_ok: usize = outs.iter().filter(|o| o.ok.is_ok()).map(|o| o.ninsn).sum();
            let ins_all: usize = outs.iter().map(|o| o.ninsn).sum();
            let bytes: usize = outs.iter().filter(|o| o.ok.is_ok()).map(|o| o.body.len()).sum();
            if let Some(out) = arg(&args, "--out") {
                let mut s = String::new();
                s.push_str(&format!("{{\"init_s\": {:.4}, \"wall_s\": {:.4}, \"threads\": {}, \"results\": [\n", t_init, wall, nth));
                for (k, o) in outs.iter().enumerate() {
                    let st = match &o.ok {
                        Ok(()) => jstr(if o.approx { "ok-approx" } else { "ok" }),
                        Err(v) => jlist(v),
                    };
                    s.push_str(&format!("[{}, {}, {}, {}, 0, {}]{}\n", o.e, st, o.ninsn, o.body.len(), o.irreducible, if k + 1 < outs.len() { "," } else { "" }));
                }
                s.push_str("]}\n");
                std::fs::write(out, s).unwrap();
            }
            let mut top: Vec<(String, usize)> = status_counts(&outs).into_iter().collect();
            top.sort_by(|a, b| b.1.cmp(&a.1));
            println!(
                "{}/{} functions emitted ({:.2}%; {} use x87 transcendental/constant imports, not bit-exact), insns {}/{} ({:.2}%), code {} B, wall {:.3}s with {} threads (image+census load {:.3}s)",
                ok, outs.len(), 100.0 * ok as f64 / outs.len() as f64, approx, ins_ok, ins_all, 100.0 * ins_ok as f64 / ins_all.max(1) as f64, bytes, wall, nth, t_init
            );
            println!("top unsupported: {:?}", &top[..top.len().min(12)]);
        }
        "emit" => {
            let mut entries = read_list(&arg(&args, "--funcs").expect("--funcs"), &im);
            if let Some(cap) = arg(&args, "--closure") {
                entries = closure(&im, &entries, cap.parse().unwrap());
            }
            let t1 = Instant::now();
            let b = build_standalone(&im, &entries, flag(&args, "--bench"), jobs, turbo);
            let emit_s = t1.elapsed().as_secs_f64();
            std::fs::write(arg(&args, "--out").expect("--out"), &b.wasm).unwrap();
            let ok: Vec<&FnOut> = b.outs.iter().filter(|o| o.ok.is_ok()).collect();
            let ni: usize = ok.iter().map(|o| o.ninsn).sum();
            let mut x87 = vec![];
            let mut abi_list = vec![];
            let mut flags_in = vec![];
            let mut foreign = vec![];
            let mut uns = vec![];
            for o in &b.outs {
                if o.ok.is_ok() && (o.sig != (0, 0) || o.approx) {
                    x87.push(format!("\"{:x}\": [{}, {}, {}]", o.e, o.sig.0, o.sig.1, o.approx));
                }
                if o.ok.is_ok() && o.abi != fc::Abi::Full {
                    abi_list.push(format!("\"{:x}\": \"{}\"", o.e, o.abi.name()));
                }
                if o.ok.is_ok() && o.flags_in != 0 {
                    flags_in.push(format!("\"{:x}\": {}", o.e, o.flags_in));
                }
                if o.ok.is_ok() && !o.foreign.is_empty() {
                    foreign.push(format!("\"{:x}\": [{}]", o.e, o.foreign.iter().map(|t| format!("\"{:x}\"", t)).collect::<Vec<_>>().join(", ")));
                }
                if let Err(v) = &o.ok {
                    uns.push(format!("\"{:x}\": {}", o.e, jlist(v)));
                }
            }
            let mut abic: Vec<String> = b.abi_counts.iter().map(|(k, v)| format!("\"{}\": {}", k, v)).collect();
            abic.sort();
            let sites: u64 = b.outs.iter().map(|o| o.inlined as u64).sum();
            let snips: Vec<String> = b.snippets.iter().map(|t| format!("\"{:x}\"", t)).collect();
            let rep = format!(
                "{{\"inlined_sites\": {}, \"functions\": {}, \"ok\": {}, \"x86_insns_ok\": {}, \"wasm_bytes\": {}, \"code_section\": {}, \"le500\": {}, \"abi_counts\": {{{}}}, \"emit_s\": {:.4}, \"lifter_init_s\": {:.4}, \"threads\": {}, \"abi\": {{{}}}, \"x87\": {{{}}}, \"flags_in\": {{{}}}, \"foreign\": {{{}}}, \"unsupported\": {{{}}}, \"snippets\": [{}]}}",
                sites, entries.len(), ok.len(), ni, b.wasm.len(), b.code_section, b.le500, abic.join(", "), emit_s, t_init, threads(jobs), abi_list.join(", "), x87.join(", "), flags_in.join(", "), foreign.join(", "), uns.join(", "), snips.join(", ")
            );
            if let Some(p) = arg(&args, "--report") {
                std::fs::write(p, &rep).unwrap();
            }
            println!("{}", &rep[..rep.len().min(600)]);
        }
        "obj" => {
            let entries = read_list(&arg(&args, "--funcs").expect("--funcs"), &im);
            let cfuncs = read_list(&arg(&args, "--cfuncs").unwrap_or_default(), &im);
            let base = u32::from_str_radix(arg(&args, "--base").unwrap_or("0xf9ff0000".into()).trim_start_matches("0x"), 16).unwrap();
            let t1 = Instant::now();
            let mut o = obj::Obj::new(&entries, &cfuncs, base);
            o.set_persite_icall(turbo.persite_icall);
            o.cfg.ic_targets = std::sync::Arc::new(read_ic_profile(&arg(&args, "--ic-profile").unwrap_or_default()));
            o.opts = turbo;
            let (data, rep) = o.build(&im, jobs);
            let emit_s = t1.elapsed().as_secs_f64();
            std::fs::write(arg(&args, "--out").expect("--out"), &data).unwrap();
            let rep = rep.replace("\"EMIT_S\"", &format!("{:.4}", emit_s)).replace("\"INIT_S\"", &format!("{:.4}", t_init));
            if let Some(p) = arg(&args, "--report") {
                std::fs::write(p, &rep).unwrap();
            }
            println!("{}", &rep[..rep.len().min(600)]);
        }
        "audit" => {
            use iced_x86::Mnemonic as M;
            use std::sync::atomic::{AtomicU64, Ordering};
            let mut entries: Vec<u32> = im.funcs.keys().copied().collect();
            entries.sort_unstable();
            let nth = threads(jobs);
            let shared = fc::SharedSigs::new(&im);
            let mut cfg_base = fc::ModCfg::census();
            cfg_base.slim_abi = true;
            let cfg_base = std::sync::Arc::new(cfg_base);
            let stats: Vec<AtomicU64> = (0..32).map(|_| AtomicU64::new(0)).collect();
            let next = std::sync::atomic::AtomicUsize::new(0);
            std::thread::scope(|s| {
                for _ in 0..nth {
                    let shared = std::sync::Arc::clone(&shared);
                    let cfg_base = std::sync::Arc::clone(&cfg_base);
                    let stats = &stats;
                    let next = &next;
                    let entries = &entries;
                    let im = &im;
                    std::thread::Builder::new().stack_size(128 << 20).spawn_scoped(s, move || {
                        let mut cx = fc::Cx::with_shared(im, (*cfg_base).clone(), shared);
                        let mut loc = [0u64; 32];
                        loop {
                            let k = next.fetch_add(256, Ordering::Relaxed);
                            if k >= entries.len() { break; }
                            for &e in &entries[k..(k + 256).min(entries.len())] {
                                let Ok(fc) = fc::analyze_fn(&mut cx, e) else { continue };
                                loc[0] += 1; // ok fns
                                if fc.flags_in != 0 { loc[1] += 1; } // fns reading Ctx flags_in
                                if fc.zero_cs_local { loc[2] += 1; } // zero callee-saved
                                if fc.saved_cs_local { loc[3] += 1; } // saved callee-saved
                                for p in &fc.ps {
                                    loc[4] += 1; // total flag producers
                                    if p.mat == 0 && p.fused.is_empty() {
                                        loc[5] += 1; // dead flag producers (already elided)
                                    } else {
                                        loc[6] += 1; // live flag producers
                                        if p.mat != 0 { loc[7] += 1; } // materialized (cross-block or multi-consumer)
                                        let needs_fab = match p.kind {
                                            fc::PK::Logic => false,
                                            fc::PK::Add | fc::PK::Sub => {
                                                p.mat & (fc::CF | fc::OF | fc::AF) != 0
                                                    || p.fused.iter().any(|&(cc, r)| match cc {
                                                        Some(c) => fc::cc_flags(c) & (fc::CF | fc::OF | fc::AF) != 0,
                                                        None => r & (fc::CF | fc::OF | fc::AF) != 0,
                                                    })
                                            }
                                            _ => true,
                                        };
                                        if !needs_fab { loc[8] += 1; } // L_FA/L_FB wasted
                                    }
                                }
                                let mut fn_has_sse_scalar = false;
                                let mut fn_has_sse_packed = false;
                                for &n in &fc.rpo_list {
                                    let nd = &fc.nodes[n];
                                    if nd.kind != fc::NK::Code { continue; }
                                    let insns = &nd.insns;
                                    // Jcc fusion checks
                                    if insns.len() >= 2 && matches!(nd.term, fc::NT::Cond) {
                                        let (ip, il) = (&insns[insns.len() - 2], &insns[insns.len() - 1]);
                                        if let front::Cls::Jcc(cc) = il.cls {
                                            if let Some(&pid) = fc.prod.get(&ip.address) {
                                                let p = &fc.ps[pid];
                                                if p.fused.len() == 1 && fc.cons.get(&il.address).copied().flatten() == Some(pid) && p.mat == 0 {
                                                    if matches!(ip.mn, M::Cmp | M::Test) { loc[9] += 1; }
                                                    else if matches!(ip.mn, M::Inc | M::Dec) && ip.ops[0].t == front::OT::Reg && ip.ops[0].reg <= 7 && matches!(cc, front::CC_E | front::CC_NE | front::CC_S | front::CC_NS) { loc[10] += 1; }
                                                    else if matches!(ip.mn, M::Add | M::Sub) && ip.ops[0].t == front::OT::Reg && ip.ops[0].reg <= 7 && matches!(cc, front::CC_E | front::CC_NE | front::CC_S | front::CC_NS) { loc[11] += 1; }
                                                    else if matches!(ip.mn, M::And | M::Or | M::Xor) && ip.ops[0].t == front::OT::Reg && ip.ops[0].reg <= 7 { loc[12] += 1; }
                                                    else if matches!(ip.mn, M::Comiss | M::Ucomiss | M::Comisd | M::Ucomisd) { loc[13] += 1; }
                                                    else if fc.x87s.get(&ip.address).map_or(false, |xs| matches!(xs.op, x87::XOp::Cmp { flags: true, .. })) { loc[14] += 1; }
                                                }
                                            }
                                        }
                                    }
                                    for idx in 0..insns.len() {
                                        let i = &insns[idx];
                                        if let Some(xs) = fc.x87s.get(&i.address) {
                                            match xs.op {
                                                x87::XOp::Arith { .. } | x87::XOp::Un(x87::UOp::Sqrt) => loc[15] += 1, // x87_nan sites
                                                x87::XOp::LdM(_) | x87::XOp::StM(_) => {
                                                    if i.ops.iter().any(|o| o.t == front::OT::Mem && o.mem.disp > 0 && o.mem.disp <= 0x10000 && o.mem.base != front::RNONE) {
                                                        loc[20] += 1; // x87 addr_fold misses
                                                    }
                                                }
                                                x87::XOp::FnstswAx => {
                                                    // check fcom/fcomp + fnstsw ax + (0..1 insn) + test ah
                                                    let has_test_ah = (idx + 1..(idx + 3).min(insns.len())).any(|j| insns[j].mn == M::Test && !insns[j].ops.is_empty() && insns[j].ops[0].t == front::OT::Reg && insns[j].ops[0].reg == 12);
                                                    if has_test_ah { loc[16] += 1; }
                                                }
                                                _ => {}
                                            }
                                            // fld [mem]; fstp [mem] copy idiom
                                            if matches!(xs.op, x87::XOp::LdM(x87::MK::F32 | x87::MK::F64)) && idx + 1 < insns.len() {
                                                if let Some(xs2) = fc.x87s.get(&insns[idx + 1].address) {
                                                    if matches!(xs2.op, x87::XOp::StM(x87::MK::F32 | x87::MK::F64)) && xs2.delta == -1 {
                                                        loc[26] += 1;
                                                    }
                                                }
                                            }
                                        } else if sse::is_sse(i) && !i.is_string() {
                                            let nm = sse::sse_name(i);
                                            if nm.ends_with("ss") || nm.ends_with("sd") {
                                                fn_has_sse_scalar = true;
                                                loc[17] += 1; // scalar SSE insns
                                                if matches!(nm.as_str(), "addss"|"subss"|"mulss"|"divss"|"sqrtss"|"rcpss"|"rsqrtss"|"addsd"|"subsd"|"mulsd"|"divsd"|"sqrtsd") {
                                                    loc[18] += 1; // fix_scalar sites
                                                }
                                            } else {
                                                fn_has_sse_packed = true;
                                                loc[27] += 1; // packed SSE insns
                                                if matches!(nm.as_str(), "addps"|"subps"|"mulps"|"divps"|"sqrtps"|"rcpps"|"rsqrtps"|"addpd"|"subpd"|"mulpd"|"divpd"|"sqrtpd") {
                                                    loc[19] += 1; // fix_packed sites
                                                }
                                            }
                                            if i.ops.iter().any(|o| o.t == front::OT::Mem && o.mem.disp > 0 && o.mem.disp <= 0x10000 && o.mem.base != front::RNONE) {
                                                loc[21] += 1; // SSE addr_fold misses
                                            }
                                            if i.mn == M::Movss && idx + 1 < insns.len() && i.ops[1].t == front::OT::Mem {
                                                let nj = &insns[idx + 1];
                                                if nj.mn == M::Shufps && nj.ops.len() >= 3 && nj.ops[0].reg == i.ops[0].reg && nj.ops[1].reg == i.ops[0].reg && (nj.ops[2].imm & 255) == 0 {
                                                    loc[22] += 1; // load32_splat sites
                                                }
                                            }
                                        } else {
                                            if matches!(i.mn, M::Add | M::Sub | M::And | M::Or | M::Xor | M::Adc | M::Sbb | M::Inc | M::Dec | M::Neg | M::Not | M::Shl | M::Shr | M::Sar)
                                                && !i.ops.is_empty() && i.ops[0].t == front::OT::Mem && i.ops[0].mem.disp > 0 && i.ops[0].mem.disp <= 0x10000 && i.ops[0].mem.base != front::RNONE
                                            {
                                                loc[23] += 1; // RMW ALU addr_fold misses
                                            }
                                            if i.mn == M::Push {
                                                loc[24] += 1; // total pushes
                                                if idx + 1 < insns.len() && insns[idx + 1].mn == M::Push {
                                                    loc[25] += 1; // adjacent push pairs
                                                }
                                            }
                                            if idx + 1 < insns.len() && matches!(i.mn, M::Cmp | M::Test) && matches!(insns[idx + 1].cls, front::Cls::Setcc(_) | front::Cls::Cmov(_)) {
                                                loc[28] += 1; // cmp/test + setcc/cmovcc
                                            }
                                            if i.mn == M::Call && !i.far {
                                                loc[31] += 1; // total calls
                                            }
                                        }
                                    }
                                }
                                if fn_has_sse_scalar && !fn_has_sse_packed { loc[29] += 1; }
                                if fn_has_sse_packed { loc[30] += 1; }
                            }
                        }
                        for idx in 0..32 { stats[idx].fetch_add(loc[idx], Ordering::Relaxed); }
                    }).unwrap();
                }
            });
            let g = |i: usize| stats[i].load(Ordering::Relaxed);
            println!("=== x2w_rs Static Superopt Audit ({} ok functions) ===", g(0));
            println!("EFLAGS: total_prods={} dead_elided={} ({:.1}%) live={} materialized={} wasted_L_FA_FB={} flags_in_fns={}",
                g(4), g(5), 100.0 * g(5) as f64 / g(4).max(1) as f64, g(6), g(7), g(8), g(1));
            println!("JCC FUSION: base_cmp_test={} NEW_dec_inc={} NEW_add_sub={} NEW_logic={} NEW_ucomi={} NEW_fcomi={} cmp_set_cmov={} fcomp_fnstsw_test_ah={}",
                g(9), g(10), g(11), g(12), g(13), g(14), g(28), g(16));
            println!("FP/NaN/SIMD: x87_nan={} fix_scalar={} fix_packed={} sse_scalar_insns={} sse_packed_insns={} sse_scalar_only_fns={} sse_packed_fns={} load32_splat={} fld_fstp_copy={}",
                g(15), g(18), g(19), g(17), g(27), g(29), g(30), g(22), g(26));
            println!("ADDR_FOLD MISSES: x87={} sse={} rmw_alu={} TOTAL={}", g(20), g(21), g(23), g(20) + g(21) + g(23));
            println!("PUSH/ABI: total_push={} adj_push_pairs={} calls={} zero_cs_local_fns={} saved_cs_local_fns={}",
                g(24), g(25), g(31), g(2), g(3));
        }
        "sig" => {
            // x87 signature (pops, pushes) and direct-compile result of each --funcs entry
            let mut cx = fc::Cx::new(&im, fc::ModCfg::census());
            for e in read_list(&arg(&args, "--funcs").expect("--funcs"), &im) {
                let mut f = fc::FnCompiler::new(&cx, e, false);
                let ok = f.compile(&mut cx).map(|_| ()).map_err(|er| format!("{:?}", er));
                println!("{:x} sig {:?} compile {:?} fsig {:?}", e, cx.x87sig(e), ok, f.sig);
            }
        }
        "sigaudit" => {
            // functions compiled x87-transparent (no x87 code: ST0 result dropped, 0.0 returned) whose full x87
            // signature says they return ST0 (a callee's result left on the stack)
            let mut entries: Vec<u32> = im.funcs.keys().copied().collect();
            entries.sort_unstable();
            let mut cx = fc::Cx::new(&im, fc::ModCfg::census());
            let (mut n_ok, mut n_tr, mut bad) = (0, 0, vec![]);
            for &e in &entries {
                let mut f = fc::FnCompiler::new(&cx, e, false);
                if f.compile(&mut cx).is_err() {
                    continue;
                }
                n_ok += 1;
                if f.transparent {
                    n_tr += 1;
                    if let Some(s) = cx.x87sig(e) {
                        if s.1 > 0 {
                            bad.push((e, s));
                        }
                    }
                }
            }
            println!("ok {} transparent {} transparent-but-returns-ST0 {}", n_ok, n_tr, bad.len());
            for (e, s) in bad.iter().take(20) {
                println!("  {:x} sig {:?}", e, s);
            }
            if let Some(out) = arg(&args, "--out") {
                std::fs::write(out, bad.iter().map(|(e, _)| format!("{:x}\n", e)).collect::<String>()).unwrap();
            }
        }
        _ => {
            eprintln!("usage: x2w_rs census|emit|obj ...");
            std::process::exit(2);
        }
    }
}

/// roots + direct call / tail-jump targets, breadth first, at most cap functions (x86_to_wasm.py closure)
fn closure(im: &front::Image, roots: &[u32], cap: usize) -> Vec<u32> {
    use iced_x86::Mnemonic;
    let mut out: Vec<u32> = vec![];
    let mut have = std::collections::HashSet::new();
    for &r in roots {
        if have.insert(r) {
            out.push(r);
        }
    }
    let mut todo: std::collections::VecDeque<u32> = roots.iter().copied().collect();
    let mut l = front::Lifter::new(im);
    while let Some(e) = todo.pop_front() {
        if out.len() >= cap {
            break;
        }
        let Ok(b) = l.body(e) else { continue };
        for a in &b.order {
            let i = &b.seen[a];
            if matches!(i.mn, Mnemonic::Call | Mnemonic::Jmp) && !i.far && !i.ops.is_empty() && i.ops[0].t == front::OT::Imm {
                let t = i.ops[0].imm as u32;
                if im.is_func(t) && !have.contains(&t) && out.len() < cap {
                    have.insert(t);
                    out.push(t);
                    todo.push_back(t);
                }
            }
        }
    }
    out
}
