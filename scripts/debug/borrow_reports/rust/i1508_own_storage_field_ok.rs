enum Slot<'a> { None, Some(&'a i32) }
fn read(slot: &Slot) -> i32 {
    match slot {
        Slot::None => 0,
        Slot::Some(value) => **value,
    }
}
struct Own<'a> { link: &'a i32, count: i32 }
impl<'a> Own<'a> {
    fn new(link: &'a i32) -> Self { Own { link, count: 3 } }
}
fn make<'a>(own: &Own<'a>) -> Slot<'a> { Slot::Some(&*own.link) }
fn main() {
    let n = 3;
    let mut own = Own::new(&n);
    let slot = make(&own);
    own.count = 4;
    std::process::exit(read(&slot) - 3);
}
