#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
trait Made<'s> { fn make(x: &'s i32) -> Self; }
impl<'a> Made<'a> for View<'a> { fn make(x: &'a i32) -> Self { View { value: x } } }
#[derive(Clone, Copy)]
struct Boxed<T> { held: T }
struct Cell<T> { item: T, m: i32 }
impl<T: Copy> Cell<T> {
  fn new(item: T) -> Self { Cell { item, m: 1 } }
  fn set(&mut self, next: T) { self.item = next; }
  fn peek(&self) -> &T { &self.item }
  fn own(&self) -> &i32 { &self.m }
  fn get<'s>(&'s self) -> Boxed<T> where T: Made<'s> { Boxed { held: T::make(&self.m) } }
}
fn mix<'s, T: Copy + Made<'s>>(to: &mut Cell<T>, from: &'s mut Cell<T>) { let b = from.get(); let t = b.held; to.set(t); }
fn main() {
  let p = 1;
  let o = 1;
  let mut c = Cell::new(View { value: &p });
  { let mut from = Cell::new(View { value: &o }); mix(&mut c, &mut from); }
  std::process::exit(*c.peek().value - 1);
}
