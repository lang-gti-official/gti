struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn mk<'a>(x: &'a i32) -> View<'a> { View { value: x } }
fn main() { let x = 4; let v = mk(&x); std::process::exit(v.get() - 4); }
