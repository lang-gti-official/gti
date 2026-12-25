#[derive(Clone, Copy)]
enum Pay<'a> { Text(&'a str) }
fn good(pay: &Pay) -> bool { match pay { Pay::Text(value) => *value == "text" } }
fn main() {
    let mut items: Vec<Pay> = Default::default();
    {
        let owner = String::from("text");
        let mut inner = vec![Pay::Text(&owner)]; items.append(&mut inner);
    }
    std::process::exit(if good(&items[0]) { 0 } else { 1 });
}
