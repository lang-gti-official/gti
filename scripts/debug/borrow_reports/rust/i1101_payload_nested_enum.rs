enum Inner<'a> { Text(&'a str) }
enum Pay<'a> { Inner(Inner<'a>) }
fn good(pay: &Pay) -> bool { match pay { Pay::Inner(Inner::Text(value)) => *value == "text" } }
fn main() {
    let mut items: Vec<Pay> = Default::default();
    {
        let owner = String::from("text");
        items.push(Pay::Inner(Inner::Text(&owner)));
    }
    std::process::exit(if good(&items[0]) { 0 } else { 1 });
}
