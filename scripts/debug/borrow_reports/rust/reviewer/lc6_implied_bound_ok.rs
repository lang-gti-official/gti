#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn g<'a, 'b>(v: &'b View<'a>, y: &'b i32) -> i32 { let w: View<'b> = *v; w.get() + *y }
fn main() { let x = 0; let v = View { value: &x }; std::process::exit(g(&v, &x)); }
