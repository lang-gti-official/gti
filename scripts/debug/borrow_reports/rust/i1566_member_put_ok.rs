use std::any::Any;
enum Slot<'a> { None, Some(&'a str) }
fn read(slot: &Slot) -> i32 {
    match slot { Slot::None => 9, Slot::Some(value) => if value.starts_with('a') { 1 } else { 7 } }
}
struct Bytes { bytes: Box<dyn Any> }
impl Bytes {
    fn new() -> Self { Bytes { bytes: Box::new(0) } }
    fn put<T: 'static>(&mut self, value: T) { self.bytes = Box::new(value); }
    fn get<T: 'static>(&self) -> &T { self.bytes.downcast_ref::<T>().unwrap() }
}
struct Outer { b: Bytes }
impl Outer {
    fn set(&mut self, t: &'static str) { self.b.put(Slot::Some(t)); }
}
fn main() {
  let mut s = Outer { b: Bytes::new() };
  {
    let o = String::from("abcdefghijklmnopqrstuvwxyz0123456789");
    s.set("abc");
  }
  let seen = read(s.b.get::<Slot>());
  std::process::exit(seen - 1);
}
