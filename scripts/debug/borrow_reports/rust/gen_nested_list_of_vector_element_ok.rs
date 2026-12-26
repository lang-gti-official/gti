#![allow(warnings)]
fn yes() -> bool { true }
fn take_vector(_: Vec<i32>) {}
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
  let mut p: Vec<i32> = Vec::new();
  p.push(1);
  let mut o: Vec<i32> = Vec::new();
  o.push(1);
  let mut out = Vec::new();
  o.reserve(4096);
  o[0] = 2;
  keep(&mut out, &o[0]);
  let seen = if out.len() > 0 { 1 } else { 2 };
  std::process::exit(seen - 1);
}
