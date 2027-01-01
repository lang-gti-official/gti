#![allow(dead_code)]
enum V<'a> { None, R(&'a i32) }
fn add<'a>(list: &mut Vec<V<'a>>, x: &'a i32) { list.push(V::R(x)); }
fn main() { let mut l = vec![]; { let x = 7; add(&mut l, &x); } std::process::exit(match &l[0] { V::R(f) => **f, V::None => 0 }); }
