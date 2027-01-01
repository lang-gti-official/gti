struct Guard<'a> { owner: &'a mut i32 }
impl<'a> Drop for Guard<'a> { fn drop(&mut self) { *self.owner = 0; } }
fn escape<'a>(value: Guard<'a>) -> &'a mut i32 {
    &mut *value.owner
}
fn main() {
    let mut value = 7;
    let r = escape(Guard { owner: &mut value });
    std::process::exit(*r - 7);
}
