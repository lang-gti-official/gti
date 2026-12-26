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
  fn inner<'s>(&'s self) -> T where T: Made<'s> { T::make(&self.m) }
  fn get<'s>(&'s self) -> T where T: Made<'s> { let t = self.inner(); let u = t; u }
}
fn mix<'s, T: Copy + Made<'s>>(to: &mut Cell<T>, from: &'s mut Cell<T>) { to.set(from.get()); }
fn main() {
  let p = 1;
  let o = 1;
  let mut c = Cell::new(View { value: &p });
  { let mut from = Cell::new(View { value: &o }); mix(&mut c, &mut from); }
  std::process::exit(*c.peek().value - 1);
}
