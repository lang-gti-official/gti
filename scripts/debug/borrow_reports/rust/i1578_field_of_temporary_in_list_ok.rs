#[derive(Clone, Copy)]
struct V<'a> { p: &'a i32 }
struct Plain { n: i32 }

fn main() {
    let four = Plain { n: std::env::args().count() as i32 };
    let mut kept = Vec::new();
    kept.push(V { p: &four.n });
    std::process::exit(*kept[0].p - 1);
}
