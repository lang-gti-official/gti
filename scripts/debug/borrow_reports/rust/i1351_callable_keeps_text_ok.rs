use std::cell::RefCell;
use std::rc::Rc;
struct Owned<'a> { keep: Box<dyn FnMut(&'a str) + 'a> }
fn fill<'a>(owned: &mut Owned<'a>, kept: &Rc<RefCell<Vec<&'a str>>>) {
    let target = kept.clone();
    owned.keep = Box::new(move |x| target.borrow_mut().push(x));
}
fn main() {
    let owner = String::from("a text long enough for the heap, yes");
    let kept = Rc::new(RefCell::new(Vec::new()));
    let mut owned = Owned { keep: Box::new(|_| {}) };
    fill(&mut owned, &kept);
    (owned.keep)(&owner);
    let values = kept.borrow();
    std::process::exit(if values[0] == "a text long enough for the heap, yes" { 0 } else { 1 });
}
