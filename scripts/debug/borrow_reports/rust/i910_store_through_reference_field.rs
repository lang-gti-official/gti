struct View<'x> { value: &'x i32 }
struct Target<'l, 'x> { list: &'l mut Vec<View<'x>> }
fn fill(items: &mut Vec<View<'_>>, value: i32) {
    let owner = value;
    let target = Target { list: items };
    target.list.push(View { value: &owner });
}
fn main() {
    let mut items = vec![];
    fill(&mut items, 0);
    std::process::exit(*items[0].value);
}
