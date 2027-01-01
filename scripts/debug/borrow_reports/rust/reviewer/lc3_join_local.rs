struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn pick<'a>(x: &'a i32, k: bool) -> View<'a> {
    let local = 1;
    let mut v = View { value: x };
    if k { v = View { value: &local }; }
    v
}
fn main() { let x = 0; std::process::exit(pick(&x, true).get()); }
