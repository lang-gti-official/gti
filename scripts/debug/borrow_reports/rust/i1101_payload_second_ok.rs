enum Pay<'a> { Both(i32, &'a str) }
fn good(pay: &Pay) -> bool { match pay { Pay::Both(number, value) => *value == "text" && *number == 1 } }
fn main() {
    let owner = String::from("text");
    let mut items: Vec<Pay> = Default::default();
    {
        items.push(Pay::Both(1, &owner));
    }
    std::process::exit(if good(&items[0]) { 0 } else { 1 });
}
