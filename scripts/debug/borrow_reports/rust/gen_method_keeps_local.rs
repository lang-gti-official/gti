#![allow(warnings)]
fn yes() -> bool { true }
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
#[derive(Clone, Copy)]
enum Wrap<'a> { None, Some(View<'a>) }
fn read(c: &Wrap) -> i32 { match c { Wrap::None => 9, Wrap::Some(view) => *view.value } }
struct Sink<'a> { items: Vec<Wrap<'a>> }
impl<'a> Sink<'a> {
  fn new() -> Self { Sink { items: Vec::new() } }
  fn add(&mut self, x: &'a i32) { let local = 1i32; self.items.push(Wrap::Some(View { value: &local })); }
}

fn main() {
  let mut p = 1i32;
  let mut o = 1i32;
  let mut sink = Sink::new();
  if yes() {
  sink.add(&o);
  }
  let seen = if sink.items.len() > 0 { 1 } else { 2 };
  o = 2;
  std::process::exit(seen - 1);
}
