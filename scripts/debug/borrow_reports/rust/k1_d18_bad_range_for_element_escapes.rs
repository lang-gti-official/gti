#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
fn first<'a>(anchor: &'a i32) -> View<'a> { let items = vec![1]; let mut v = View::new(anchor); for e in &items { v = View::new(e); } v }
fn main() {
    let n = 1; let v = first(&n);
    std::process::exit(v.get() - 1);
}
