struct Named<'a> { name: &'a str }
impl<'a> Named<'a> {
    fn new(name: &'a str) -> Self { Named { name } }
    fn size(&self) -> usize { self.name.len() }
}
fn make() -> Named<'static> {
    let text = String::from("abc");
    Named::new(&text)
}
fn main() { std::process::exit(if make().size() == 3 { 0 } else { 1 }); }
