#[derive(Clone, Copy)]
struct V<'a> { n: &'a i32 }
fn main() {
    let o = 1;
    let k = 0;
    let mut out = V { n: &o };
    { let v = V { n: &k }; let p: *const V = &v; out = V { n: unsafe { (*p).n } }; }
    std::process::exit(*out.n);
}
