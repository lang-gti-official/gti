#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn main() {
    let x = 7;
    let p: Option<Box<View>> = Some(Box::new(View { value: &x }));
    std::process::exit(p.unwrap().get() - 7);
}
