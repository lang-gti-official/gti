#[derive(Clone, Copy)]
struct V<'a> { p: &'a i32 }
struct Plain { n: i32 }
struct W<'a> { v: V<'a> }

fn main() {
    let one = 1;
    let mut kept = W { v: V { p: &one } };
    kept.v = V { p: &Plain { n: std::env::args().count() as i32 }.n };
    std::process::exit(*kept.v.p - 1);
}
