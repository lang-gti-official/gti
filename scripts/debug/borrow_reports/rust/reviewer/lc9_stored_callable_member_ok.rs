fn add<'a>(l: &mut Vec<&'a str>, t: &'a str) { l.push(t); }
struct Runner<X, Y> { f: Box<dyn Fn(&mut X, Y)> }
impl<X, Y> Runner<X, Y> { fn go(&self, x: &mut X, y: Y) { (self.f)(x, y) } }
fn main() {
    let r = Runner { f: Box::new(add) };
    let s = String::from("ab");
    let mut l = vec![];
    r.go(&mut l, s.as_str());
    std::process::exit(if l[0].len() == 2 { 0 } else { 1 });
}
