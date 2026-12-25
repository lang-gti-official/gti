enum Slot<'a> { None, Some(&'a i32) }
fn read(slot: &Slot) -> i32 {
    match slot {
        Slot::None => 0,
        Slot::Some(value) => **value,
    }
}
struct Own<'a> { link: &'a i32, numbers: Vec<i32> }
impl<'a> Own<'a> {
    fn new(link: &'a i32) -> Self { Own { link, numbers: vec![3] } }
}
fn make<'a>(own: &Own<'a>) -> Slot<'a> { Slot::Some(&own.numbers[0]) }
fn take(_own: Own) {}
fn main() {
    let n = 3;
    let own = Own::new(&n);
    let slot = make(&own);
    take(own);
    std::process::exit(read(&slot) - 3);
}
