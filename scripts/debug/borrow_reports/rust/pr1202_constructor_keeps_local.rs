struct View<'a> { value: &'a i32 }
struct Keeper<'a> { item: View<'a> }
impl<'a> Keeper<'a> {
    fn new(x: &'a i32) -> Self {
        let mut this = Keeper { item: View { value: x } };
        let local = 3; this.item = View { value: &local };
        this
    }
}
fn main() {
    let owner = 0;
    let keeper = Keeper::new(&owner);
    std::process::exit(*keeper.item.value);
}
