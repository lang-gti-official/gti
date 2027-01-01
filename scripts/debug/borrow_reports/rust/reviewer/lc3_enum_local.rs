#![allow(dead_code)]
enum V<'a> { None, R(&'a i32) }
fn bad<'a>(e: &mut Vec<V<'a>>) { let local = 3; e.push(V::R(&local)); }
fn main() {}
