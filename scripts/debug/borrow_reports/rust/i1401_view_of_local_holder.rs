struct View<'a> { value: &'a i32 }
#[allow(dead_code)]
struct Own<'a> { view: View<'a>, n: i32 }
impl<'a> Own<'a> { fn new(x: &'a i32) -> Self { Own { view: View { value: x }, n: 3 } } }
fn make<'a>(x: &'a i32) -> View<'a> {
    let local = Own::new(x);
    View { value: &local.n }
}
fn main() {
    let x = 0;
    std::process::exit(make(&x).value - 3);
}
