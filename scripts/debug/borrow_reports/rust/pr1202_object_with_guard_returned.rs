#![allow(dead_code)]
struct Guard<'a> { owner: &'a mut Vec<i32> }
impl Drop for Guard<'_> { fn drop(&mut self) { self.owner.clear(); } }
struct Record<'a> { guard: Guard<'a> }
fn f<'a>(s: &'a mut Vec<i32>) -> Record<'a> {
    let v = Guard { owner: s };
    Record { guard: v }
}
fn main() {
    let mut x = vec![7];
    let code = { let r = f(&mut x); x.clear(); r.guard.owner[0] - 7 };
    std::process::exit(code);
}
