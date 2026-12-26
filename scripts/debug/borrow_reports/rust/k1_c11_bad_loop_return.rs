struct Guard<'a> { owner: &'a mut i32 }
impl Drop for Guard<'_> { fn drop(&mut self) { *self.owner = 0; } }
fn f<'a>(s: &'a mut i32, t: &'a mut i32) -> &'a mut i32 { while *t < 9 { let v = Guard { owner: s }; return &mut *v.owner; } t }
fn main() {
    let mut x = 1; let mut y = 2; let r = f(&mut x, &mut y); *r = 5;
    std::process::exit(0);
}
