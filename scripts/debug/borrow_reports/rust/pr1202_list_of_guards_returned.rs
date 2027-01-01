#![allow(dead_code)]
struct Guard<'a> { owner: &'a mut Vec<i32> }
impl Drop for Guard<'_> { fn drop(&mut self) { self.owner.clear(); } }
fn f<'a>(s: &'a mut Vec<i32>) -> Vec<Guard<'a>> {
    let v = Guard { owner: s };
    let mut w = Vec::new();
    w.push(v);
    w
}
fn main() {
    let mut x = vec![7];
    let code = { let r = f(&mut x); x.clear(); r[0].owner[0] - 7 };
    std::process::exit(code);
}
