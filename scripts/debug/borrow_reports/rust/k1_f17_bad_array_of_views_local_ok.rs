#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
fn main() {
    let outer = 1; let mut all = [View::new(&outer), View::new(&outer)]; let local = 2; { all[1] = View::new(&local); }
    std::process::exit(all[1].get() - 2);
}
