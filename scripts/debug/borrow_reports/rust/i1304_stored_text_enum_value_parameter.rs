#[derive(Clone, Copy)]
enum V<'a> { None, R(&'a str) }
fn f(o: &mut Vec<V>, s: String) { o.push(V::R(&s)); }
fn main() {
    let z = String::from("0123456789");
    let mut o = vec![];
    f(&mut o, z);
    std::process::exit(o.len() as i32 - 1);
}
