use std::cell::RefCell;
fn main() {
    let owner = String::from("text");
    let cell: RefCell<Vec<&str>> = RefCell::new(vec![]);
    cell.borrow_mut().push(&owner);
    let same = cell.borrow()[0] == "text";
    std::process::exit(if same { 0 } else { 1 });
}
