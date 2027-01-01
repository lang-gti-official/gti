#![allow(dead_code)]
struct Guard<'a> { owner: &'a mut i32 }
impl Drop for Guard<'_> { fn drop(&mut self) { *self.owner = 0; } }
struct View<'a> { at: &'a i32 }
fn f<'a>(s: &'a mut i32) -> View<'a> {
    let v = Guard { owner: s };
    View { at: &*v.owner }
}
fn main() { let mut x = 7; let r = f(&mut x); std::process::exit(*r.at - 7); }
