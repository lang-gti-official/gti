struct View<'a> { value: &'a i32 }
struct Keeper<'a> { item: View<'a> }
impl<'a> Keeper<'a> {
    fn new(x: &'a i32, other: &i32) -> Self {
        let mut this = Keeper { item: View { value: x } };
        this.item = View { value: other };
        this
    }
}
fn make<'a>(x: &'a i32) -> Keeper<'a> { let local = 7; Keeper::new(x, &local) }
fn main() {
    let owner = 0;
    let keeper = make(&owner);
    std::process::exit(*keeper.item.value);
}
