struct Own<'a> { link: &'a i32, numbers: Vec<i32> }
impl<'a> Own<'a> {
    fn new(link: &'a i32) -> Self { Own { link, numbers: vec![3] } }
}
struct View<'a> { value: &'a i32 }
fn make<'a>(own: &Own<'a>) -> View<'a> { View { value: &own.numbers[0] } }
fn main() {
    let n = 3;
    let mut own = Own::new(&n);
    let result = make(&own);
    for i in 0..100 { own.numbers.push(i); }
    std::process::exit(*result.value - 3);
}
