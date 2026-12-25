struct Base<'a> { list: Vec<&'a str> }
impl<'a> Base<'a> { fn put(&mut self, text: &'a str) { self.list.push(text); } }
struct Derived<'a> { base: Base<'a> }
struct Last<'a> { derived: Derived<'a> }
fn main() {
    let mut owner = String::from("a text that is long enough for the heap");
    let mut x = Last { derived: Derived { base: Base { list: vec![] } } };
    let b = &mut x.derived.base;
    b.put(&owner);
    owner = String::from("another text");
    std::process::exit(if x.derived.base.list[0] == "a text that is long enough for the heap" { 0 } else { 1 });
}
