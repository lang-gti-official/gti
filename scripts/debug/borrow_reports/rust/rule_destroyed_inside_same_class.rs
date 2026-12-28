struct Guard<'a> {
    owner: &'a mut i32,
}
impl<'a> Drop for Guard<'a> {
    fn drop(&mut self) {
        *self.owner = 0;
    }
}
struct Holder<T> {
    item: T,
}
fn field<'a>(s: &'a mut i32) -> &'a mut i32 {
    let v = Holder { item: Holder { item: Guard { owner: s } } };
    &mut *v.item.item.owner
}
fn main() {
    let mut x = 1;
    let y = field(&mut x);
    *y = 0;
    std::process::exit(x);
}
