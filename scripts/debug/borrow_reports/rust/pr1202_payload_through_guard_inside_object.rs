#![allow(dead_code)]
struct Guard<'a> { owner: &'a mut Vec<i32> }
impl Drop for Guard<'_> { fn drop(&mut self) { self.owner.clear(); } }
struct Holder<'a> { guard: Guard<'a> }
struct View<'a> { at: &'a i32 }
enum Found<'a> { Some(View<'a>), None }
fn read(f: &Found) -> i32 { match f { Found::Some(v) => *v.at, Found::None => 0 } }
fn f<'a>(s: &'a mut Vec<i32>) -> Found<'a> {
    let v = Holder { guard: Guard { owner: s } };
    Found::Some(View { at: &v.guard.owner[0] })
}
fn main() { let mut x = vec![7]; let r = f(&mut x); std::process::exit(read(&r) - 7); }
