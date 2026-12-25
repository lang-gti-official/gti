struct Root<'a, 'b> { first: &'a i32, second: &'b i32 }
struct Swapped<'a, 'b> { base: Root<'b, 'a> }
impl<'a, 'b> Swapped<'a, 'b> {
    fn new(first: &'a i32, second: &'b i32) -> Self { Swapped { base: Root { first: second, second: first } } }
}
fn pick<'a>(input: &'a i32) -> &'a i32 { let local = 9; let view = Swapped::new(&local, input); view.base.first }
fn main() {
    let value = 7; let r = pick(&value);
    std::process::exit(*r - 7);
}
