use std::marker::PhantomData;
struct Root<'a, 'b> { first: &'a i32, second: &'b i32 }
struct Both<'a, 'b> { base: Root<'a, 'a>, b: PhantomData<&'b i32> }
impl<'a, 'b> Both<'a, 'b> {
    fn new(first: &'a i32, second: &'b i32) -> Self { Both { base: Root { first, second }, b: PhantomData } }
}
fn pick<'a>(input: &'a i32) -> &'a i32 { let local = 9; let view = Both::new(input, &local); view.base.second }
fn main() {
    let value = 7; let r = pick(&value);
    std::process::exit(*r - 9);
}
