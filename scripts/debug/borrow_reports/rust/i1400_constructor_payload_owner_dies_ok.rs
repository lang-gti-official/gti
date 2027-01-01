#[allow(dead_code)]
enum Found<'a> { Some(&'a str), None }
struct Wrap<'a> { found: Found<'a> }
impl<'a> Wrap<'a> {
    fn new(text: &'a String) -> Self { Wrap { found: Found::Some(text) } }
    fn same(&self) -> bool {
        match &self.found { Found::Some(text) => *text == "a text long enough for the heap, yes", Found::None => false }
    }
}
fn make(owner: &String) -> Wrap<'_> { Wrap::new(owner) }
fn main() {
    let owner = String::from("a text long enough for the heap, yes");
    let wrap = make(&owner);
    std::process::exit(if wrap.same() { 0 } else { 1 });
}
