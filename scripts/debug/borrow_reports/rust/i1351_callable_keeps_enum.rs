use std::cell::RefCell;
use std::rc::Rc;
#[derive(Clone, Copy)]
enum Item<'a> { None, Some(&'a str) }
struct Owned<'o> { keep: Box<dyn FnMut(Item<'_>) + 'o> }
fn main() {
    let kept = Rc::new(RefCell::new(Vec::new()));
    let target = kept.clone();
    let mut owned = Owned { keep: Box::new(|_| {}) };
    owned.keep = Box::new(move |x| target.borrow_mut().push(x));
    {
        let owner = String::from("a text long enough for the heap, yes");
        (owned.keep)(Item::Some(&owner));
    }
    let values = kept.borrow();
    std::process::exit(match values[0] { Item::Some(text) => if text == "a text long enough for the heap, yes" { 0 } else { 1 }, Item::None => 2 });
}
