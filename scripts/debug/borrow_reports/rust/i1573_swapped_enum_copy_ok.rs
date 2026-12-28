enum Both<'a, 'b> { None, Some(&'a i32, &'b i32) }
type Flip<'a, 'b> = Both<'b, 'a>;
fn pass<'a, 'b>(v: Both<'a, 'b>) -> Both<'a, 'b> { let w = v; w }
fn main() {
    let (one, two) = (1, 2);
    match pass(Both::Some(&one, &two)) {
        Both::None => std::process::exit(1),
        Both::Some(first, second) => std::process::exit(second - first - 1),
    }
}
