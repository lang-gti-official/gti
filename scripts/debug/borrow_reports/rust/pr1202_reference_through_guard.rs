#![allow(dead_code)]
struct Guard<'a> { owner: &'a mut Vec<i32> }
impl Drop for Guard<'_> { fn drop(&mut self) { self.owner.clear(); } }
fn f<'a>(s: &'a mut Vec<i32>) -> &'a i32 {
    let v = Guard { owner: s };
    &v.owner[0]
}
fn main() { let mut x = vec![7]; let r = f(&mut x); std::process::exit(*r - 7); }
