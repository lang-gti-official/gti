struct Peek<'a> { r: &'a i32 }
impl Drop for Peek<'_> { fn drop(&mut self) { let _n = *self.r; } }
fn main() { let mut v = vec![]; let x = 1; v.push(Peek { r: &x }); }
