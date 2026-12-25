#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn main() {
    let x = 7;
    let mut held: Option<View> = None;
    held.replace(View { value: &x });
    std::process::exit(held.unwrap().get() - 7);
}
