#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
struct Box_<T> { item: T }
impl<T: Copy> Box_<T> {
    fn new(item: T) -> Self { Box_ { item } }
    fn set(&mut self, v: T) { self.item = v; }
    fn get(&self) -> T { self.item }
}
fn mix<'a>(dst: &mut Box_<View<'a>>, src: &mut Box_<View<'a>>) { dst.set(src.get()); }
fn main() {
    let x = 3; let y = 4;
    let mut p = Box_::new(View { value: &x });
    let mut q = Box_::new(View { value: &y });
    mix(&mut p, &mut q);
    std::process::exit(p.get().get() - 4);
}
