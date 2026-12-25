#[derive(Clone, Copy)]
enum Pay<'a> { Text(&'a str) }
fn good(pay: &Pay) -> bool { match pay { Pay::Text(value) => *value == "text" } }
fn main() {
    let mut items: Vec<Pay> = Default::default();
    {
        let owner = String::from("text");
        items.resize(1, Pay::Text(&owner));
    }
    std::process::exit(if good(&items[0]) { 0 } else { 1 });
}
