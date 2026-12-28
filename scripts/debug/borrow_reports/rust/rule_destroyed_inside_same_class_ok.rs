struct Quiet<'a> {
    owner: &'a mut i32,
}
struct Holder<T> {
    item: T,
}
fn field<'a>(s: &'a mut i32) -> &'a mut i32 {
    let v = Holder { item: Holder { item: Quiet { owner: s } } };
    &mut *v.item.item.owner
}
fn main() {
    let mut x = 1;
    let y = field(&mut x);
    *y = 0;
    std::process::exit(x);
}
