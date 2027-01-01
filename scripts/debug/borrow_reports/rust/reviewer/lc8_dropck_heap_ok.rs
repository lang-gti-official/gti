struct Peek<'a> { r: &'a Vec<i32> }
impl<'a> Drop for Peek<'a> { fn drop(&mut self) { let _n = self.r[0]; } }
fn main() {
    let mut x = vec![];
    x.push(5);
    let mut v = vec![];
    v.push(Peek { r: &x });
}
