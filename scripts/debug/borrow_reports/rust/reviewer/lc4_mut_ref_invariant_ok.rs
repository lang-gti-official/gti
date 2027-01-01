#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
struct Box_<T> { item: T }
impl<T: Copy> Box_<T> {
    fn new(item: T) -> Self { Box_ { item } }
    fn set(&mut self, v: T) { self.item = v; }
    fn get(&self) -> T { self.item }
}
fn put<'a>(b: &mut Box_<View<'a>>, v: View<'a>) { b.set(v); }
fn main() {
    let o = 0;
    let i = 7;
    let mut lo = Box_::new(View { value: &o });
    put(&mut lo, View { value: &i });
    std::process::exit(lo.get().get() - 7);
}
