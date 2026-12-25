struct Pair<'a> { held: &'a i32, count: i32 }
struct View<'a> { value: &'a i32 }
fn part<'a>(pair: &Pair<'a>) -> &'a i32 { pair.held }
fn keep<'a>(out: &mut Vec<View<'a>>, pair: Pair<'a>) { out.push(View { value: part(&pair) }); }
fn main() {
    let owner = 0;
    let mut out = vec![];
    keep(&mut out, Pair { held: &owner, count: 0 });
    std::process::exit(*out[0].value);
}
