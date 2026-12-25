#![allow(unused)]
struct Peek<'a>(&'a i32);
impl<'a> Drop for Peek<'a> { fn drop(&mut self) { let _n = *self.0; } }
fn looker<'q>() -> Box<dyn FnMut(Peek<'q>) + 'static> { Box::new(|y| { let _ = y.0; }) }
fn main() { let mut f = looker(); let x = 1; f(Peek(&x)); }
