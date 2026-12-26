#[derive(Clone, Copy)]
struct V<'a> { p: &'a i32 }
fn v(p: &i32) -> V<'_> { V { p } }
struct Plain { n: i32 }

fn main() {
    let four = Plain { n: std::env::args().count() as i32 };
    let kept = v(&four.n);
    std::process::exit(*kept.p - 1);
}
