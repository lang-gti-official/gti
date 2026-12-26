#[derive(Clone, Copy)]
enum V<'a> { None, R(&'a str) }
fn f<'a>(o: &mut Vec<V<'a>>, s: &'a str) { let l = String::from("a local text that is long enough for the heap"); let mut c = s; c = &l; o.push(V::R(c)); }
fn main() {
    let z = String::from("0123456789");
    let mut o = vec![];
    f(&mut o, &z);
    std::process::exit(o.len() as i32 - 1);
}
