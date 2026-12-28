fn yes() -> bool { true }
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
struct Reads<'a> { owner: &'a i32 }
impl Drop for Reads<'_> { fn drop(&mut self) { let _n = *self.owner; } }
fn list_of<'a>(x: &'a i32) -> Vec<View<'a>> { vec![View::new(x)] }
fn wrap<'a>(l: Vec<View<'a>>) -> Vec<View<'a>> { l }
fn f<'a>(x: &'a mut i32, y: &'a i32) -> Vec<View<'a>> { if yes() { list_of(Reads { owner: y }.owner) } else { wrap(list_of(Reads { owner: y }.owner)) } }
fn main() {
    let mut x = 1; let y = 2;
    std::process::exit(f(&mut x, &y)[0].get() - 2);
}
