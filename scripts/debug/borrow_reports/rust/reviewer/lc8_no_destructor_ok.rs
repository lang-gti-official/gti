#![allow(dead_code)]
struct View<'a> { value: &'a i32 }
fn main() { let mut v = vec![]; let x = 1; v.push(View { value: &x }); }
