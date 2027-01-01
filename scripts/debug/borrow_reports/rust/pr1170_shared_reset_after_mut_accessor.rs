use std::cell::RefCell;
struct Store { cell: RefCell<Vec<i32>> }
impl Store {
    fn items(&mut self) -> &Vec<i32> { self.cell.get_mut() }
    fn reset(&self) { let _old = self.cell.replace(vec![]); }
}
fn main() {
    let mut store = Store { cell: RefCell::new(vec![]) };
    store.cell.get_mut().push(0);
    let items = store.items();
    let first = &items[0];
    store.reset();
    std::process::exit(*first);
}
