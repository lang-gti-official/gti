use std::cell::RefCell;
fn main() {
    let cell: RefCell<Vec<&str>> = RefCell::new(vec![]);
    {
        let owner = String::from("text");
        cell.borrow_mut().push(&owner);
    }
    let same = cell.borrow()[0] == "text";
    std::process::exit(if same { 0 } else { 1 });
}
