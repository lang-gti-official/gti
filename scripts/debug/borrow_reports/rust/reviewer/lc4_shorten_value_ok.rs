#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn both<'a>(x: View<'a>, y: View<'a>) -> i32 { x.get() + y.get() }
fn main() { let o = 0; let lo = View { value: &o }; { let i = 0; let sh = View { value: &i }; if both(lo, sh) != 0 { std::process::exit(1); } } std::process::exit(lo.get()); }
