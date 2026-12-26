#![allow(warnings)]
fn yes() -> bool { true }
struct Box2 { n: i32, m: i32 }
fn take_box(_: Box2) {}
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
#[derive(Clone, Copy)]
enum Wrap<'a> { None, Some(View<'a>) }
fn read(c: &Wrap) -> i32 { match c { Wrap::None => 9, Wrap::Some(view) => *view.value } }
fn keep<'a>(out: &mut Vec<Vec<Wrap<'a>>>, x: &'a i32) {
  let part = vec![Wrap::Some(View { value: x })];
  out.push(part);
}

fn main() {
  let mut p = Box2 { n: 1, m: 5 };
  let mut o = Box2 { n: 1, m: 5 };
  let mut out = Vec::new();
  {
  if yes() {
  keep(&mut out, &o.n);
  }
  }
  let seen = if out.len() > 0 { 1 } else { 2 };
  std::process::exit(seen - 1);
}
