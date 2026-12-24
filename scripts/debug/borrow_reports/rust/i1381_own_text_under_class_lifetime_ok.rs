struct Own<'a> { name: String, text: &'a str }
impl<'a> Own<'a> {
    fn new(text: &'a str) -> Self {
        Own { name: String::from("a name long enough to live on the heap"), text }
    }
    fn get(&self) -> &'a str { self.text }
}
fn main() {
    let held = String::from("held");
    let mut seen = "";
    {
        let own = Own::new(held.as_str());
        seen = own.get();
    }
    let _other = String::from("another text of the very same length!!");
    std::process::exit(if seen == "held" { 0 } else { 1 });
}
