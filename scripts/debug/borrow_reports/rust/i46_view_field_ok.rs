struct Named<'a> { name: &'a str }
impl<'a> Named<'a> {
    fn new(name: &'a str) -> Self { Named { name } }
    fn size(&self) -> usize { self.name.len() }
}
fn main() {
    let text = String::from("abc");
    let named = Named::new(&text);
    std::process::exit(if named.size() == 3 { 0 } else { 1 });
}
