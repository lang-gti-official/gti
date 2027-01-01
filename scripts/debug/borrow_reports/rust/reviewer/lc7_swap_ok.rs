fn swap_views<'a>(x: &mut &'a str, y: &mut &'a str) { let t = *x; *x = *y; *y = t; }
fn main() {
    let a = String::from("ab");
    let b = String::from("c");
    let mut lo: &str = &a;
    let mut sh: &str = &b;
    swap_views(&mut lo, &mut sh);
    std::process::exit(if lo.len() == 1 { 0 } else { 1 });
}
