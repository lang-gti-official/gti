struct Label { body: String }
impl Label { fn text(&self) -> &str { &self.body } }
struct Pair<'a> { first: &'a Label, second: &'a Label }
impl<'a> Pair<'a> { fn text(&self) -> &str { self.first.text() } }
fn main() {
    let label = Label { body: String::from("text") };
    let mut list = vec![];
    list.push(Pair { first: &label, second: &label });
    std::process::exit(if list[0].text() == "text" { 0 } else { 1 });
}
