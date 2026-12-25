struct Label<'a> { text: &'a str }
impl Drop for Label<'_> { fn drop(&mut self) { println!("{}", self.text); } }
fn main() {
    let mut owner = String::from("text");
    let mut label = Label { text: "literal" };
    label.text = &owner;
    owner = String::from("a new text");
    label = Label { text: "literal" };
}
