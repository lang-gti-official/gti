struct Peek<'a> { r: &'a Vec<i32> }
impl Drop for Peek<'_> { fn drop(&mut self) { let _n = self.r[0]; } }
fn main() {
    let mut v = vec![];
    let mut x = vec![];
    x.push(5);
    v.push(Peek { r: &x });
}
