struct Both<'a, 'b> { first: &'a i32, second: &'b i32 }
type Flip<'a, 'b> = Both<'b, 'a>;
fn make<'a, 'b>(left: &'a i32, right: &'b i32) -> Flip<'a, 'b> {
    Both { first: right, second: left }
}
fn first<'a, 'b>(both: Both<'a, 'b>) -> &'a i32 { both.first }
fn main() {
    let right = 1;
    let mut left = 1;
    let r = first(make(&left, &right));
    left = 7;
    std::process::exit(*r - 1);
}
