#![allow(warnings)]
fn yes() -> bool { true }
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
#[derive(Clone, Copy)]
enum Wrap<'a> { None, Some(View<'a>) }
fn read(c: &Wrap) -> i32 { match c { Wrap::None => 9, Wrap::Some(view) => *view.value } }
fn keep<'a>(out: &mut Vec<Vec<Wrap<'a>>>, x: &'a i32) {
  let local = 1i32;
  let part = vec![Wrap::Some(View { value: &local })];
  out.push(part);
}

fn main() {
  let mut p = 1i32;
  let mut o = 1i32;
  let mut out = Vec::new();
  keep(&mut out, &o);
  let seen = if out.len() > 0 { 1 } else { 2 };
  o = 2;
  std::process::exit(seen - 1);
}
