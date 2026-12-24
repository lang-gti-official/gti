struct Base<'a> { list: Vec<&'a str> }
impl<'a> Base<'a> { fn put(&mut self, text: &'a str) { self.list.push(text); } }
struct Derived<'a> { base: Base<'a> }
fn main() {
    let mut owner = String::from("a text that is long enough for the heap");
    let mut x = Derived { base: Base { list: vec![] } };
    let b = &mut x.base;
    b.list.push(&owner);
    owner = String::from("another text");
    std::process::exit(if x.base.list[0] == "a text that is long enough for the heap" { 0 } else { 1 });
}
