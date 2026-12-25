fn yes() -> bool { true }
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
fn main() {
    let outer = 1; let mut v = View::new(&outer); while yes() { let local = 5; v = View::new(&local); break; }
    std::process::exit(v.get());
}
