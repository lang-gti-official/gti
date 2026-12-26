use std::cell::RefCell;
use std::rc::Rc;
#[derive(Clone, Copy)]
enum Item<'a> { None, Some(&'a str) }
struct Owned<'a> { keep: Box<dyn FnMut(Item<'a>) + 'a> }
fn fill<'a>(owned: &mut Owned<'a>, kept: &Rc<RefCell<Vec<Item<'a>>>>) {
    let target = kept.clone();
    owned.keep = Box::new(move |x| target.borrow_mut().push(x));
}
fn main() {
    let owner = String::from("a text long enough for the heap, yes");
    let kept = Rc::new(RefCell::new(Vec::new()));
    let mut owned = Owned { keep: Box::new(|_| {}) };
    fill(&mut owned, &kept);
    (owned.keep)(Item::Some(&owner));
    let values = kept.borrow();
    std::process::exit(match values[0] { Item::Some(text) => if text == "a text long enough for the heap, yes" { 0 } else { 1 }, Item::None => 2 });
}
