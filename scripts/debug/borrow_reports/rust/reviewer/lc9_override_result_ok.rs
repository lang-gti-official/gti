trait Source { fn pick(&self, hint: &i32) -> &i32; }
struct Fixed { n: i32 }
impl Source for Fixed { fn pick(&self, _hint: &i32) -> &i32 { &self.n } }
fn ask<'s>(src: &'s dyn Source, hint: &i32) -> &'s i32 { src.pick(hint) }
fn main() {
    let f = Fixed { n: 3 };
    let out;
    { let h = 9; let r = ask(&f, &h); out = *r; }
    let r2 = ask(&f, &out);
    std::process::exit(*r2 - 3);
}
