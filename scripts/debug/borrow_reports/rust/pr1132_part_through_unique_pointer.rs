struct Item<'a> { text: &'a str }
fn main() {
    let mut owner = String::from("text");
    let mut item = Box::new(Item { text: "none" });
    item.text = &owner;
    let part = &item.text[0..4];
    owner = String::from("a new text");
    std::process::exit(if part == "text" { 0 } else { 1 });
}
