use std::cell::RefCell;
use std::rc::Rc;
struct Owned<'o> { keep: Box<dyn FnMut(&str) + 'o> }
fn main() {
    let kept = Rc::new(RefCell::new(Vec::new()));
    let target = kept.clone();
    let mut owned = Owned { keep: Box::new(|_| {}) };
    owned.keep = Box::new(move |x| target.borrow_mut().push(x));
    {
        let owner = String::from("a text long enough for the heap, yes");
        (owned.keep)(&owner);
    }
    let values = kept.borrow();
    std::process::exit(if values[0] == "a text long enough for the heap, yes" { 0 } else { 1 });
}
