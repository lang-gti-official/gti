#[derive(Clone, Copy)]
struct V<'a> { p: &'a i32 }
struct Plain { n: i32 }
struct W<'a> { v: V<'a> }

fn main() {
    let one = 1;
    let four = Plain { n: std::env::args().count() as i32 };
    let mut kept = W { v: V { p: &one } };
    kept.v = V { p: &four.n };
    std::process::exit(*kept.v.p - 1);
}
