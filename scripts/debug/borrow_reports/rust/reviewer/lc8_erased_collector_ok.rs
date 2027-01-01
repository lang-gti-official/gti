#![allow(unused)]
struct Peek<'a>(&'a i32);
impl<'a> Drop for Peek<'a> { fn drop(&mut self) { let _n = *self.0; } }
fn collector<'q>() -> Box<dyn FnMut(Peek<'q>) + 'q> { let mut seen: Vec<Peek<'q>> = Vec::new(); Box::new(move |y| seen.push(y)) }
fn main() { let x = 1; let mut f = collector(); f(Peek(&x)); }
