#![allow(dead_code)]
struct Guard<'a> { owner: &'a Vec<i32> }
impl Drop for Guard<'_> { fn drop(&mut self) { let _n = self.owner.len(); } }
fn through<'a>(c: &Guard<'a>) -> &'a i32 { &c.owner[0] }
fn f<'a>(s: &'a mut Vec<i32>) -> &'a i32 { let v = Guard { owner: s }; (|q: &Guard<'a>| through(q))(&v) }
fn main() { let mut x = vec![7]; let r = f(&mut x); std::process::exit(*r - 7); }
