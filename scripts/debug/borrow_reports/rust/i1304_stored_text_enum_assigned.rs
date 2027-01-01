#[derive(Clone, Copy)]
enum V<'a> { None, R(&'a str) }
fn get(a: &V) -> i32 { match a { V::None => 0, V::R(t) => t.len() as i32 } }
fn f(o: &mut V, _s: &str) { let l = String::from("a local text that is long enough for the heap"); *o = V::R(&l); }
fn main() {
    let z = String::from("0123456789");
    let mut o = V::None;
    f(&mut o, &z);
    std::process::exit(get(&o) - 10);
}
