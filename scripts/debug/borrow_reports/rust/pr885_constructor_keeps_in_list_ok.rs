struct View<'a> { value: &'a i32 }
struct Shelf<'a> { list: Vec<View<'a>> }
impl<'a> Shelf<'a> { fn new(first: View<'a>) -> Self { let mut list = vec![]; list.push(first); Shelf { list } } }
fn main() {
    let owner = 0;
    let shelf = Shelf::new(View { value: &owner });
    std::process::exit(*shelf.list[0].value);
}
