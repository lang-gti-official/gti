#[derive(Clone, Copy)]
struct V<'a> { n: &'a i32 }
fn main() {
    let o = 0;
    let mut out = V { n: &o };
    { let k = 1; let v = V { n: &k }; let p: *const V = &v; out = V { n: unsafe { (*p).n } }; }
    std::process::exit(*out.n);
}
