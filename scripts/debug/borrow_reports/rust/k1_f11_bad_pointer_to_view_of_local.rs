#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
fn main() {
    let outer = 1; let mut keep = View::new(&outer); { let local = 2; let p: *mut View = &mut keep; unsafe { *p = View::new(&local); } }
    std::process::exit(keep.get() - 2);
}
