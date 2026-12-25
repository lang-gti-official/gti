#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
struct Box_<T> { item: T }
impl<T: Copy> Box_<T> {
    fn new(item: T) -> Self { Box_ { item } }
    fn set(&mut self, v: T) { self.item = v; }
    fn get(&self) -> T { self.item }
}
fn keep<'a>(b: &mut Box_<View<'a>>, x: &'a i32) { b.set(View { value: x }); }
fn main() { let x = 1; let y = 0; let mut b = Box_::new(View { value: &x }); keep(&mut b, &y); std::process::exit(b.get().get()); }
