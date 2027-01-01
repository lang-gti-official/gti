#[derive(Clone, Copy)]
enum V<'a> { None, R(&'a str) }
enum N<'a> { None, In(V<'a>) }
fn f(o: &mut Vec<N>, _s: &str) { let l = String::from("a local text that is long enough for the heap"); o.push(N::In(V::R(&l))); }
fn main() {
    let z = String::from("0123456789");
    let mut o = vec![];
    f(&mut o, &z);
    std::process::exit(o.len() as i32 - 1);
}
