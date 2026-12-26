fn yes() -> bool { true }
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
struct Guard<'a> { owner: &'a mut i32 }
impl Drop for Guard<'_> { fn drop(&mut self) { *self.owner = 0; } }
fn list_of<'a>(x: &'a i32) -> Vec<View<'a>> { vec![View::new(x)] }
fn wrap<'a>(l: Vec<View<'a>>) -> Vec<View<'a>> { l }
fn f<'a>(x: &'a mut i32, y: &'a i32) -> Vec<View<'a>> { if yes() { wrap(if yes() { list_of(y) } else { list_of(&*Guard { owner: x }.owner) }) } else { list_of(y) } }
fn main() {
    let mut x = 1; let y = 2;
    std::process::exit(f(&mut x, &y)[0].get());
}
