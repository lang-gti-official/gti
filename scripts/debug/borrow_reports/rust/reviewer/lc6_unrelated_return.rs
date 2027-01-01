#![allow(dead_code)]
fn f<'a, 'b>(_x: &'a i32, y: &'b i32) -> &'a i32 { y }
fn main() {}
