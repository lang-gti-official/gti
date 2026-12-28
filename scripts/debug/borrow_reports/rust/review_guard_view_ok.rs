use std::cell::RefCell;
struct Text { value: String }
impl Text { fn view(&self) -> &str { &self.value } }
fn main() {
    let cell = RefCell::new(Text { value: String::new() });
    cell.borrow_mut().value = String::from("a text long enough for the heap, yes");
    let same = cell.borrow().view() == "a text long enough for the heap, yes";
    cell.borrow_mut().value = String::from("another text");
    std::process::exit(if same { 0 } else { 1 });
}
