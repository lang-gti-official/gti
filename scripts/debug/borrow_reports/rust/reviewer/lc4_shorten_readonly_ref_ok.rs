#![allow(dead_code)]
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
struct Box_<T> { item: T }
impl<T: Copy> Box_<T> {
    fn new(item: T) -> Self { Box_ { item } }
    fn set(&mut self, v: T) { self.item = v; }
    fn get(&self) -> T { self.item }
}
fn both<'a>(x: &Box_<View<'a>>, y: View<'a>) -> i32 { x.get().get() + y.get() }
fn main() { let o = 0; let lo = Box_::new(View { value: &o }); { let i = 0; if both(&lo, View { value: &i }) != 0 { std::process::exit(1); } } std::process::exit(lo.get().get()); }
