#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
fn main() {
    let outer = 1; let mut v = View::new(&outer); for i in 0..3 { let local = i; if i == 1 { v = View::new(&local); continue; } }
    std::process::exit(v.get());
}
