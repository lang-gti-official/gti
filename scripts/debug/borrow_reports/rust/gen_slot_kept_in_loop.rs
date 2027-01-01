#![allow(warnings)]
fn yes() -> bool { true }
#[derive(Clone, Copy)]
enum Slot<'a> { None, Some(&'a i32) }
fn read(c: &Slot) -> i32 { match c { Slot::None => 9, Slot::Some(value) => **value } }
fn keep<'a>(out: &mut Vec<Slot<'a>>, x: &'a i32) {
  out.push(Slot::Some(x));
}

fn main() {
  let mut p = 1i32;
  let mut o = 1i32;
  let mut out = Vec::new();
  for _ in 0..2 {
  keep(&mut out, &o);
  }
  o = 2;
  let seen = if out.len() > 0 { 1 } else { 2 };
  std::process::exit(seen - 1);
}
