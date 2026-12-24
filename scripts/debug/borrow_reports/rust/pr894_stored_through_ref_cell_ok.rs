use std::cell::RefCell;
fn put<'a>(cell: &RefCell<Vec<&'a str>>, text: &'a str) { cell.borrow_mut().push(text); }
fn main() {
    let owner = String::from("text");
    let cell: RefCell<Vec<&str>> = RefCell::new(vec![]);
    put(&cell, &owner);
    let same = cell.borrow()[0] == "text";
    std::process::exit(if same { 0 } else { 1 });
}
