#[derive(Clone, Copy)]
enum Pay<'a> { Text(&'a str) }
fn good(pay: &Pay) -> bool { match pay { Pay::Text(value) => *value == "text" } }
trait Shape { fn check(&self) -> bool; }
struct Label<'a> { pay: Pay<'a> }
impl Shape for Label<'_> { fn check(&self) -> bool { good(&self.pay) } }
fn make() -> Box<Label<'static>> {
    Box::new(Label { pay: Pay::Text("text") })
}
fn main() {
    let shape = make();
    std::process::exit(if shape.check() { 0 } else { 1 });
}
