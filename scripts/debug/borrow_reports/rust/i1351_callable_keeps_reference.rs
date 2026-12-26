use std::cell::RefCell;
use std::rc::Rc;
struct View<'a> { r: &'a i32 }
struct Owned<'o> { keep: Box<dyn FnMut(&i32) + 'o> }
fn main() {
    let kept = Rc::new(RefCell::new(Vec::new()));
    let target = kept.clone();
    let mut owned = Owned { keep: Box::new(|_| {}) };
    owned.keep = Box::new(move |x| target.borrow_mut().push(View { r: x }));
    {
        let owner = vec![41];
        (owned.keep)(&owner[0]);
    }
    let values = kept.borrow();
    std::process::exit(*values[0].r - 41);
}
