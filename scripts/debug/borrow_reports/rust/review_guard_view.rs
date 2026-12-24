use std::cell::RefCell;
struct Text { value: String }
impl Text { fn view(&self) -> &str { &self.value } }
fn main() {
    let cell = RefCell::new(Text { value: String::new() });
    cell.borrow_mut().value = String::from("a text long enough for the heap, yes");
    let held = cell.borrow().view();
    cell.borrow_mut().value = String::from("another text");
    std::process::exit(if held == "a text long enough for the heap, yes" { 0 } else { 1 });
}
