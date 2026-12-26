#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
fn main() {
    let outer = 1; let mut v = View::new(&outer); let mut i = 0; loop { let local = i; if i == 0 { v = View::new(&local); } i += 1; if i >= 2 { break; } }
    std::process::exit(v.get());
}
