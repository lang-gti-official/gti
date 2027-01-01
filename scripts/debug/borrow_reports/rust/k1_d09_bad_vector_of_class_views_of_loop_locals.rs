#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
fn main() {
    let mut all = Vec::new(); for i in 0..2 { let local = i; all.push(View::new(&local)); }
    std::process::exit(all[0].get());
}
