struct Label<'a> { text: &'a str }
impl Drop for Label<'_> { fn drop(&mut self) { println!("{}", self.text); } }
fn main() {
    let mut label = Label { text: "literal" };
    {
        let owner = String::from("text");
        label.text = &owner;
    }
}
