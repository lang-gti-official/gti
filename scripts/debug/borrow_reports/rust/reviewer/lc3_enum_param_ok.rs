enum V<'a> { None, R(&'a i32) }
fn good<'a>(e: &mut Vec<V<'a>>, x: &'a i32) { e.push(V::R(x)); }
fn main() {}
