use std::cell::RefCell;
fn add<'a>(names: &RefCell<Vec<&'a str>>, text: &'a str) { names.borrow_mut().push(text); }
fn main() {
    let names = RefCell::new(vec![]);
    { let owner = String::from("text"); add(&names, &owner); }
    let size = names.borrow().len();
    std::process::exit(if size == 1 { 0 } else { 1 });
}
