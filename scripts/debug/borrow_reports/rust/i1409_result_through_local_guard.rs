struct Guard<'a> { owner: &'a mut i32 }
impl<'a> Drop for Guard<'a> { fn drop(&mut self) { *self.owner = 0; } }
fn escape<'a>(source: &'a mut i32) -> &'a mut i32 {
    let value = Guard { owner: source };
    &mut *value.owner
}
fn main() {
    let mut value = 7;
    let r = escape(&mut value);
    std::process::exit(*r - 7);
}
