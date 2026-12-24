fn pick<'a>(x: &'a i32, y: &'a i32, n: i32) -> &'a i32 { if n == 0 { x } else { pick(y, x, n - 1) } }
fn main() {
    let o = 1;
    let mut q = 0;
    let f = pick(&o, &q, 1);
    q = 2;
    std::process::exit(*f);
}
