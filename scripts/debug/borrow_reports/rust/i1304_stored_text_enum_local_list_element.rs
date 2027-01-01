#[derive(Clone, Copy)]
enum V<'a> { None, R(&'a str) }
fn f(o: &mut Vec<V>, _s: &str) { let k = vec![String::from("some long text for the heap, really long")]; o.push(V::R(&k[0])); }
fn main() {
    let z = String::from("0123456789");
    let mut o = vec![];
    f(&mut o, &z);
    std::process::exit(o.len() as i32 - 1);
}
