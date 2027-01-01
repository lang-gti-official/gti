struct Named<'a> { name: &'a str }
impl<'a> Named<'a> {
    fn new(owner: &'a String) -> Self { Named { name: owner.as_str() } }
    fn size(&self) -> usize { self.name.len() }
}
fn main() {
    let mut text = String::from("abc");
    let named = Named::new(&text);
    text.clear();
    std::process::exit(if named.size() == 3 { 0 } else { 1 });
}
