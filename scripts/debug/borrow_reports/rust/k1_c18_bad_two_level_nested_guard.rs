struct Guard<'a> { owner: &'a mut i32 }
impl Drop for Guard<'_> { fn drop(&mut self) { *self.owner = 0; } }
struct In<'a> { g: Guard<'a> }
struct Out<'a> { i: In<'a> }
fn f<'a>(s: &'a mut i32, t: &'a mut i32) -> &'a mut i32 { let v = Out { i: In { g: Guard { owner: s } } }; &mut *v.i.g.owner }
fn main() {
    let mut x = 1; let mut y = 2; let r = f(&mut x, &mut y); *r = 5;
    std::process::exit(0);
}
