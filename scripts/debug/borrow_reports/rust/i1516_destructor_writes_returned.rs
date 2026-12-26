// #1516: The destructor writes through a mut reference that was already returned as read-only.
struct Late<'a> { n: &'a mut i32 }
impl<'a> Drop for Late<'a> { fn drop(&mut self) { *self.n = 2; } }
fn escape<'a>(n: &'a mut i32) -> &'a i32 {
    let late = Late { n };
    &*late.n
}
fn main() {
    let mut n = 1;
    std::process::exit(*escape(&mut n) - 1);
}
