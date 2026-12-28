#![allow(dead_code)]
struct Guard<'a> { owner: &'a mut Vec<i32> }
impl Drop for Guard<'_> { fn drop(&mut self) { self.owner.clear(); } }
struct Holder<'a> { guard: Guard<'a> }
struct View<'a> { at: &'a i32 }
fn f<'a>(s: &'a mut Vec<i32>) -> Vec<View<'a>> {
    let v = Holder { guard: Guard { owner: s } };
    let mut w = Vec::new();
    w.push(View { at: &v.guard.owner[0] });
    w
}
fn main() { let mut x = vec![7]; let r = f(&mut x); std::process::exit(*r[0].at - 7); }
