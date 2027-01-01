struct View<'a> { value: &'a i32 }
struct Keeper<'a> { item: View<'a> }
impl<'a> Keeper<'a> {
    fn new(x: &'a i32) -> Self {
        let mut this = Keeper { item: View { value: x } };
        let view = View { value: x }; this.item = view;
        this
    }
}
fn main() {
    let owner = 0;
    let keeper = Keeper::new(&owner);
    std::process::exit(*keeper.item.value);
}
