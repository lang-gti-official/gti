fn add<'a>(l: &mut Vec<&'a str>, t: &'a str) { l.push(t); }
fn run<X, Y>(f: &dyn Fn(&mut X, Y), x: &mut X, y: Y) { f(x, y) }
fn main() {
    let mut l = vec![];
    { let s = String::from("ab"); run(&add, &mut l, s.as_str()); }
    std::process::exit(if l[0].len() == 2 { 0 } else { 1 });
}
