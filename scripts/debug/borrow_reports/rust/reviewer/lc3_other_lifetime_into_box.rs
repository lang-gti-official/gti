#![allow(dead_code)]
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
struct Box_<T> { item: T }
impl<T: Copy> Box_<T> {
    fn new(item: T) -> Self { Box_ { item } }
    fn set(&mut self, v: T) { self.item = v; }
    fn get(&self) -> T { self.item }
}
fn keep<'a, 'b>(bx: &mut Box_<View<'a>>, x: &'b i32) { bx.set(View { value: x }); }
fn main() {}
