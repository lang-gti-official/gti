#![allow(warnings)]
fn yes() -> bool { true }
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
#[derive(Clone, Copy)]
enum Wrap<'a> { None, Some(View<'a>) }
fn read(c: &Wrap) -> i32 { match c { Wrap::None => 9, Wrap::Some(view) => *view.value } }
fn keep<'a>(out: &mut Vec<Wrap<'a>>, x: &'a i32) {
  out.push(Wrap::Some(View { value: x }));
}

fn main() {
  let mut p = 1i32;
  let mut out = Vec::new();
  {
  let mut o = 1i32;
  if yes() {
  keep(&mut out, &o);
  }
  }
  let seen = if out.len() > 0 { 1 } else { 2 };
  std::process::exit(seen - 1);
}
