#[derive(Clone, Copy)]
enum V<'a> { None, R(&'a str) }
fn id(a: &str) -> &str { a }
fn f(o: &mut Vec<V>, _s: &str) { let l = String::from("a local text that is long enough for the heap"); o.push(V::R(id(&l))); }
fn main() {
    let z = String::from("0123456789");
    let mut o = vec![];
    f(&mut o, &z);
    std::process::exit(o.len() as i32 - 1);
}
