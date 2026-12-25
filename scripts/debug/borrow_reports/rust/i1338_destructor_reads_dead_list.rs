struct Peek<'a> { value: &'a Vec<i32> }
impl Drop for Peek<'_> { fn drop(&mut self) { let _seen = self.value[0]; } }
fn main() {
    let mut list = vec![];
    let x = vec![1];
    list.push(Peek { value: &x });
}
