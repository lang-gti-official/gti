struct Peek<'a> { r: &'a i32 }
impl<'a> Drop for Peek<'a> { fn drop(&mut self) { let _n = *self.r; } }
fn main() {
    let x = 1;
    let mut v = vec![];
    v.push(Peek { r: &x });
}
