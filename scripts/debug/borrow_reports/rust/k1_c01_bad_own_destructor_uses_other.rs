struct Hold2<'a> { first: &'a mut i32, other: &'a mut i32 }
impl Drop for Hold2<'_> { fn drop(&mut self) { *self.other = 0; } }
fn f<'a>(s: &'a mut i32, t: &'a mut i32) -> &'a mut i32 { let v = Hold2 { first: s, other: t }; &mut *v.other }
fn main() {
    let mut x = 1; let mut y = 2; let r = f(&mut x, &mut y); *r = 5;
    std::process::exit(0);
}
