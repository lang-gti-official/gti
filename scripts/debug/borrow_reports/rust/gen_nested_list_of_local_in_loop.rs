#![allow(warnings)]
fn yes() -> bool { true }
struct Box2 { n: i32, m: i32 }
fn take_box(_: Box2) {}
#[derive(Clone, Copy)]
enum Slot<'a> { None, Some(&'a i32) }
fn read(c: &Slot) -> i32 { match c { Slot::None => 9, Slot::Some(value) => **value } }
fn keep<'a>(out: &mut Vec<Vec<Slot<'a>>>, x: &'a i32) {
  let local = 1i32;
  let part = vec![Slot::Some(&local)];
  out.push(part);
}

fn main() {
  let mut p = Box2 { n: 1, m: 5 };
  let mut o = Box2 { n: 1, m: 5 };
  let mut out = Vec::new();
  for _ in 0..2 {
  keep(&mut out, &o.n);
  }
  let seen = if out.len() > 0 { 1 } else { 2 };
  o.n = 2;
  std::process::exit(seen - 1);
}
