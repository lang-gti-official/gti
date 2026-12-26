#[derive(Clone, Copy)]
enum Item<'a> { None, Some(&'a str) }
struct Kept<'a> { items: Vec<Item<'a>> }
fn copy<'a>(from: &mut Kept<'a>, to: &mut Kept<'a>) {
    let mut store: Box<dyn FnMut(Item<'a>, &mut Vec<Item<'a>>)> = Box::new(|x, v| v.push(x));
    store(from.items[0], &mut to.items);
}
fn main() {
    let owner = String::from("a text long enough for the heap, yes");
    let mut to = Kept { items: Vec::new() };
    {
        let mut from = Kept { items: Vec::new() };
        from.items.push(Item::Some(&owner));
        copy(&mut from, &mut to);
    }
    std::process::exit(match to.items[0] { Item::Some(text) => if text == "a text long enough for the heap, yes" { 0 } else { 1 }, Item::None => 2 });
}
