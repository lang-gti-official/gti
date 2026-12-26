#![allow(warnings)]
fn yes() -> bool { true }
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
#[derive(Clone, Copy)]
struct Outer<'a> { tag: i32, inner: View<'a> }
fn read(c: &Outer) -> i32 { *c.inner.value }
struct Inner { n: i32 }
struct Own<'a> { inner: Inner, n: i32, m: i32, link: &'a i32 }
impl<'a> Own<'a> {
  fn new(link: &'a i32) -> Self {
    Own { inner: Inner { n: 1i32 }, n: 1i32, m: 5, link }
  }
  fn part(&self) -> &i32 { &self.n }
}
fn take_own(_: Own) {}
fn part_of<'a, 'h>(h: &'a Own<'h>) -> &'a i32 { &h.n }

fn main() {
  let mut x = 1i32;
  let mut y = 1i32;
  let mut p = Own::new(&y);
  let mut o = Own::new(&x);
  let mut out: Vec<_> = Vec::new();
  out.push(Outer { tag: 3, inner: View { value: part_of(&o) } });
  let seen = if out.len() > 0 { 1 } else { 2 };
  o.m = 6;
  std::process::exit(seen - 1);
}
