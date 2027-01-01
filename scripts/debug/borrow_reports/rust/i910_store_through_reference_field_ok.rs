struct View<'x> { value: &'x i32 }
struct Target<'l, 'x> { list: &'l mut Vec<View<'x>> }
fn fill<'a>(items: &mut Vec<View<'a>>, owner: &'a i32) {
    let target = Target { list: items };
    target.list.push(View { value: owner });
}
fn main() {
    let owner = 0;
    let mut items = vec![];
    fill(&mut items, &owner);
    std::process::exit(*items[0].value);
}
