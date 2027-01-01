#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
struct Box_<T> { item: T }
impl<T: Copy> Box_<T> {
    fn new(item: T) -> Self { Box_ { item } }
    fn set(&mut self, v: T) { self.item = v; }
    fn get(&self) -> T { self.item }
}
fn move_item<T: Copy>(dst: &mut Box_<T>, src: &mut Box_<T>) { dst.set(src.get()); }
fn main() {
    let outer = 0;
    let mut a = Box_::new(View { value: &outer });
    {
        let inner = 7;
        let mut b = Box_::new(View { value: &inner });
        move_item(&mut a, &mut b);
    }
    std::process::exit(a.get().get());
}
