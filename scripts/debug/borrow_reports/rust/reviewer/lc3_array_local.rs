#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn bad<'a>(slots: &mut [View<'a>; 1]) { let local = 3; slots[0] = View { value: &local }; }
fn main() {
    let x = 1;
    let mut slots = [View { value: &x }];
    bad(&mut slots);
    std::process::exit(slots[0].get());
}
