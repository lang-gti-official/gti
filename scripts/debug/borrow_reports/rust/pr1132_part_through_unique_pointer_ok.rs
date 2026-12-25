struct Item<'a> { text: &'a str }
fn main() {
    let owner = String::from("text");
    let mut item = Box::new(Item { text: "none" });
    item.text = &owner;
    let part = &item.text[0..4];
    std::process::exit(if part == "text" { 0 } else { 1 });
}
