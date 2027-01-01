struct Keep<'a> { text: &'a str }
impl<'a> Keep<'a> {
    fn get(&self) -> &'a str { self.text }
    fn set(&mut self, text: &'a str) { self.text = text; }
}
fn size(text: &&str) -> i32 { text.len() as i32 }
fn main() {
    let owner = String::from("abc");
    let mut keep = Keep { text: "abcd" };
    keep.set(&owner);
    std::process::exit(size(&keep.get()) - 3);
}
