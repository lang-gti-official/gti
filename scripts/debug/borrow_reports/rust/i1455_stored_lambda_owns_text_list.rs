struct Texts<'a> { list: Vec<&'a str> }
impl<'a> Texts<'a> { fn good(&self) -> bool { self.list[0] == "a text that is long enough to need the heap" } }
fn main() {
    let mut check: Box<dyn Fn() -> bool + '_> = Box::new(|| false);
    {
        let owner = String::from("a text that is long enough to need the heap");
        let mut texts = Texts { list: vec![] };
        texts.list.push(owner.as_str());
        check = Box::new(move || texts.good());
    }
    std::process::exit(if check() { 0 } else { 1 });
}
