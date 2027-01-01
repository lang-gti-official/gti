#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
enum Maybe<T> { None, Some(T) }
fn main() {
    let x = 7;
    let mut held = Maybe::None;
    held = Maybe::Some(View { value: &x });
    std::process::exit(match &held { Maybe::Some(v) => v.get() - 7, Maybe::None => 1 });
}
