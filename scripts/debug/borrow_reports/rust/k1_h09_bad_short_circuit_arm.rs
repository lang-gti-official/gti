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
fn keep<'a>(into: &mut Vec<View<'a>>, x: &'a i32) -> bool { into.push(View::new(x)); true }
fn f<'a>(x: &'a mut i32, y: &'a i32) -> Vec<View<'a>> { let mut l = list_of(y); let _b = yes() && keep(&mut l, &*Guard { owner: x }.owner); l }
fn main() {
    let mut x = 1; let y = 2;
    std::process::exit(f(&mut x, &y)[0].get());
}
