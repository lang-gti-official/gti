trait Shape<'a> { fn label(&self) -> &'a str { "" } }
struct Named<'a> { text: &'a str }
impl<'a> Shape<'a> for Named<'a> { fn label(&self) -> &'a str { self.text } }
fn check(shape: &dyn Shape) -> bool { shape.label() == "text" }
fn main() {
    let owner = String::from("text");
    let named = Named { text: &owner };
    std::process::exit(if check(&named) { 0 } else { 1 });
}
