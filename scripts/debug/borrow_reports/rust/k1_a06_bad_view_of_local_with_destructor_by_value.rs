#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> {
    fn new(value: &'a i32) -> Self { View { value } }
    fn get(&self) -> i32 { *self.value }
}
struct Own { v: i32 }
impl Drop for Own { fn drop(&mut self) {} }
impl Own { fn get(&self) -> &i32 { &self.v } }
fn f<'a>(x: &'a i32) -> View<'a> { let o = Own { v: 1 }; View::new(&o.v) }
fn main() {
    let n = 3; let v = f(&n);
    std::process::exit(v.get() - 1);
}
