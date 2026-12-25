#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
struct Box_<T> { item: T }
impl<T: Copy> Box_<T> {
    fn new(item: T) -> Self { Box_ { item } }
    fn set(&mut self, v: T) { self.item = v; }
    fn get(&self) -> T { self.item }
}
struct Shelf<T> { base: Box_<T> }
impl<T: Copy> Shelf<T> { fn put(&mut self, v: T) { self.base.set(v); } }
fn main() {
    let outer = 0;
    let inner = 7;
    let mut s = Shelf { base: Box_::new(View { value: &outer }) };
    s.put(View { value: &inner });
    std::process::exit(s.base.get().get() - 7);
}
