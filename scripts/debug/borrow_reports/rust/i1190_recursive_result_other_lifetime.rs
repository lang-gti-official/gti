fn pick<'a, 'b>(x: &'a i32, y: &'b i32, n: i32) -> &'a i32 { if n == 0 { x } else { pick(y, x, n - 1) } }
fn main() { let o = 1; let q = 0; std::process::exit(*pick(&o, &q, 1)); }
