struct Guard<'a> { owner: &'a mut i32 }
impl Drop for Guard<'_> { fn drop(&mut self) { *self.owner = 0; } }
struct Case<'a> { g: Guard<'a> }
impl<'a> Case<'a> { fn take(&mut self) -> &'a mut i32 { &mut *self.g.owner } }
fn f<'a>(s: &'a mut i32, t: &'a mut i32) -> &'a mut i32 { let mut b = Case { g: Guard { owner: s } }; b.take() }
fn main() {
    let mut x = 1; let mut y = 2; let r = f(&mut x, &mut y); *r = 5;
    std::process::exit(0);
}
