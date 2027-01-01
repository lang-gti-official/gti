use std::cell::RefCell;
fn put<'a>(cell: &RefCell<Vec<&'a str>>, text: &'a str) { cell.borrow_mut().push(text); }
fn main() {
    let cell: RefCell<Vec<&str>> = RefCell::new(vec![]);
    {
        let owner = String::from("text");
        put(&cell, &owner);
    }
    let same = cell.borrow()[0] == "text";
    std::process::exit(if same { 0 } else { 1 });
}
