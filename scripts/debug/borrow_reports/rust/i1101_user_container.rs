#[derive(Clone, Copy)]
enum Pay<'a> { Text(&'a str) }
fn good(pay: &Pay) -> bool { match pay { Pay::Text(value) => *value == "text" } }
struct Bag<T> { list: Vec<T> }
impl<T> Default for Bag<T> { fn default() -> Self { Bag { list: vec![] } } }
impl<T> Bag<T> { fn add(&mut self, value: T) { self.list.push(value); } }
fn main() {
    let mut items: Bag<Pay> = Default::default();
    {
        let owner = String::from("text");
        items.add(Pay::Text(&owner));
    }
    std::process::exit(if good(&items.list[0]) { 0 } else { 1 });
}
