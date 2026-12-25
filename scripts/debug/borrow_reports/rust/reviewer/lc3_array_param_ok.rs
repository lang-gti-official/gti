#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn good<'a>(slots: &mut [View<'a>; 1], y: &'a i32) { slots[0] = View { value: y }; }
fn main() {
    let x = 1;
    let y = 3;
    let mut slots = [View { value: &x }];
    good(&mut slots, &y);
    std::process::exit(slots[0].get() - 3);
}
