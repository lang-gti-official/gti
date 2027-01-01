trait Source { fn pick(&self, hint: &i32) -> &i32; }
struct Echo;
impl Source for Echo { fn pick(&self, hint: &i32) -> &i32 { hint } }
fn ask<'s>(src: &'s dyn Source, hint: &i32) -> &'s i32 { src.pick(hint) }
fn use_(src: &dyn Source) -> i32 { let h = 9; let r = ask(src, &h); *r }
fn main() { let e = Echo; std::process::exit(use_(&e) - 9); }
