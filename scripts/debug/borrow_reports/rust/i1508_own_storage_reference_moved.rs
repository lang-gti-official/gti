struct Own<'a> { link: &'a i32, numbers: Vec<i32> }
impl<'a> Own<'a> {
    fn new(link: &'a i32) -> Self { Own { link, numbers: vec![3] } }
}
fn make<'a>(own: &Own<'a>) -> &'a i32 { &own.numbers[0] }
fn take(_own: Own) {}
fn main() {
    let n = 3;
    let own = Own::new(&n);
    let result = make(&own);
    take(own);
    std::process::exit(*result - 3);
}
