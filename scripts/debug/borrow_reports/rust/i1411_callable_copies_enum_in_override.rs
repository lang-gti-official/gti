#[derive(Clone, Copy)]
enum Item<'a> { None, Some(&'a str) }
struct Kept<'a> { items: Vec<Item<'a>> }
trait Mover { fn go(&mut self, from: &mut Kept<'_>, to: &mut Kept<'_>); }
struct Plain;
impl Mover for Plain {
    fn go(&mut self, from: &mut Kept<'_>, to: &mut Kept<'_>) {
        let mut store: Box<dyn FnMut(Item<'_>, &mut Vec<Item<'_>>)> = Box::new(|x, v| v.push(x));
        store(from.items[0], &mut to.items);
    }
}
fn main() {
    let mut to = Kept { items: Vec::new() };
    let mut plain = Plain;
    let mover: &mut dyn Mover = &mut plain;
    {
        let owner = String::from("a text long enough for the heap, yes");
        let mut from = Kept { items: Vec::new() };
        from.items.push(Item::Some(&owner));
        mover.go(&mut from, &mut to);
    }
    std::process::exit(match to.items[0] { Item::Some(text) => if text == "a text long enough for the heap, yes" { 0 } else { 1 }, Item::None => 2 });
}
