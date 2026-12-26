use std::cell::RefCell;
use std::rc::Rc;
struct View<'a> { r: &'a i32 }
struct Owned<'a> { keep: Box<dyn FnMut(&'a i32) + 'a> }
fn fill<'a>(owned: &mut Owned<'a>, kept: &Rc<RefCell<Vec<View<'a>>>>) {
    let target = kept.clone();
    owned.keep = Box::new(move |x| target.borrow_mut().push(View { r: x }));
}
fn main() {
    let owner = vec![41];
    let kept = Rc::new(RefCell::new(Vec::new()));
    let mut owned = Owned { keep: Box::new(|_| {}) };
    fill(&mut owned, &kept);
    (owned.keep)(&owner[0]);
    let values = kept.borrow();
    std::process::exit(*values[0].r - 41);
}
