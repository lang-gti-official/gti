struct Peek<'a> { value: &'a i32 }
impl Drop for Peek<'_> { fn drop(&mut self) { let _seen = *self.value; } }
fn main() {
    let x = 1;
    let mut list = vec![];
    list.push(Peek { value: &x });
}
