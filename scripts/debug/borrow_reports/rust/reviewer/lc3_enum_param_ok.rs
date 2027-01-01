enum V<'a> { None, R(&'a i32) }
fn good<'a>(e: &mut Vec<V<'a>>, x: &'a i32) { e.push(V::R(x)); }
fn main() {
    let x = 1;
    let mut e = Vec::new();
    good(&mut e, &x);
    std::process::exit(if e.len() == 1 { 0 } else { 1 });
}
