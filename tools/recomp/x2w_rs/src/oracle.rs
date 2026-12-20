//! Opt-in observability for the Unicorn differential tests. No changes to the object ABI.
use crate::{fc::*, front::*, wasm::F64_STORE};
use iced_x86::{Code, Decoder, DecoderOptions, Mnemonic};
use rustc_hash::FxHashMap;
use std::fmt::Write;

#[derive(Default)]
pub struct Forms {
    // Code distinguishes widths, directions and immediate encodings. Split r/m at actual use.
    counts: FxHashMap<(Mnemonic, Code, bool, bool, u8), (usize, u32)>,
}

impl Forms {
    pub fn record(&mut self, fc: &FnCompiler) {
        for &n in &fc.rpo_list {
            for i in &fc.nodes[n].insns {
                let code = Decoder::new(32, &i.bytes[..i.size as usize], DecoderOptions::NONE).decode().code();
                let mem = i.ops.iter().any(|o| o.t == OT::Mem);
                let v = self.counts.entry((i.mn, code, mem, i.lock, i.rep)).or_insert((0, i.address));
                v.0 += 1;
                v.1 = v.1.min(i.address);
            }
        }
    }

    pub fn tsv(&self) -> String {
        let mut rows: Vec<_> = self.counts.iter().collect();
        rows.sort_unstable_by_key(|&(k, _)| k);
        let mut out = String::from("mnemonic\tcode\tmemory\tlock\trep\tcount\tfirst_va\n");
        for ((mn, code, mem, lock, rep), (n, va)) in rows {
            writeln!(out, "{mn:?}\t{code:?}\t{mem}\t{lock}\t{rep}\t{n}\t{va:x}").unwrap();
        }
        out
    }
}

impl FnCompiler {
    // Publish at RET only. The ordinary ABI has no EFLAGS result. Keep inputs
    // separate from this snapshot so one call cannot change the flags home.
    pub fn snapshot(&mut self) -> R<()> {
        let addr = XB + 128;
        for f in FLAGS6 {
            self.c.i32(addr as i64);
            self.c.get(flag_local(f));
            self.c.store(32, Some((flag_local(f) - L_CF) * 4));
        }
        self.c.i32(addr as i64);
        self.c.get(L_SW);
        self.c.store(32, Some(24));
        self.c.i32(addr as i64);
        self.c.i32(self.depth as i64);
        self.c.store(32, Some(28));
        for k in 0..self.depth {
            let l = self.st(k, None)?;
            self.c.i32(addr as i64);
            self.c.get(l);
            self.c.gmem_off(F64_STORE, 32 + 8 * k as u32);
        }
        Ok(())
    }
}
