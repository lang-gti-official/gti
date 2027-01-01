// #1516: The object is destroyed before the reference is returned.
struct Late<'a> { n: &'a mut i32 }
impl<'a> Drop for Late<'a> { fn drop(&mut self) { *self.n = 2; } }
fn escape<'a>(n: &'a mut i32) -> &'a i32 {
    { let _late = Late { n: &mut *n }; }
    n
}
fn main() {
    let mut n = 1;
    std::process::exit(*escape(&mut n) - 2);
}
