#[derive(Clone, Copy)]
struct Holder<'a> { p: &'a String }
fn put<'a>(h: &mut Holder<'a>, s: &'a String) {
    let mut t = vec![];
    t.push(Holder { p: s });
    *h = t[0];
}
fn main() {
    let mut owner = String::from("text");
    let other = String::from("other");
    let mut v = Holder { p: &other };
    put(&mut v, &owner);
    owner = String::from("a new text");
    std::process::exit(if v.p == "text" { 0 } else { 1 });
}
