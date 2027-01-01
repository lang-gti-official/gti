struct Label<'a> { text: &'a str }
impl Drop for Label<'_> { fn drop(&mut self) { println!("{}", self.text); } }
fn main() {
    let owner = String::from("text");
    let mut label = Label { text: "literal" };
    label.text = &owner;
}
