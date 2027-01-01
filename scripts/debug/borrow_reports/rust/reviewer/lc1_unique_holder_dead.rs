#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn main() {
    let mut p: Option<Box<View>> = None;
    { let x = 7; p = Some(Box::new(View { value: &x })); }
    std::process::exit(p.unwrap().get());
}
