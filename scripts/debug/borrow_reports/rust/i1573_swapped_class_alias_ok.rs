struct Pair<'a, 'b> { first: &'a i32, second: &'b i32 }
type FlipPair<'a, 'b> = Pair<'b, 'a>;
fn pass<'a, 'b>(v: Pair<'a, 'b>) -> FlipPair<'b, 'a> { v }
fn main() {
    let (one, two) = (1, 2);
    let got = pass(Pair { first: &one, second: &two });
    std::process::exit(got.second - got.first - 1);
}
