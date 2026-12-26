#![allow(warnings)]
fn yes() -> bool { true }
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
fn read(c: &View) -> i32 { *c.value }
struct Inner { n: i32 }
struct Own<'a> { inner: Inner, n: i32, m: i32, link: &'a i32 }
impl<'a> Own<'a> {
  fn new(link: &'a i32) -> Self {
    Own { inner: Inner { n: 1i32 }, n: 1i32, m: 5, link }
  }
  fn part(&self) -> &i32 { &self.n }
  fn peek(&self) -> View<'_> { View { value: &self.n } }
}
fn take_own(_: Own) {}
fn keep<'a>(out: &mut Vec<View<'a>>, p: &'a Own<'_>) { let t = p.peek(); out.push(t); }

fn main() {
  let mut x = 1i32;
  let mut y = 1i32;
  let mut p = Own::new(&y);
  let mut o = Own::new(&x);
  let mut out: Vec<_> = Vec::new();
  keep(&mut out, &o);
  take_own(o);
  let seen = read(&out[0]);
  std::process::exit(seen - 1);
}
