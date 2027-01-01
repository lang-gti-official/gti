struct Pair<'a> { held: &'a i32, count: i32 }
fn own_of<'a>(pair: &Pair<'a>) -> &'a i32 { pair.held }
fn bad<'a>(pair: &Pair<'a>) -> &'a i32 { own_of(pair) }
fn main() {
    let owner = 0;
    let r = bad(&Pair { held: &owner, count: 0 });
    std::process::exit(*r);
}
