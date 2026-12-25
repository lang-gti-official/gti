trait Sized_ { fn size(&self) -> i32; }
struct Item<'a> { data: &'a str }
impl Sized_ for Item<'_> { fn size(&self) -> i32 { self.data.len() as i32 } }
fn make() -> Box<dyn Sized_> {
    let owner = String::from("text");
    let slot: Box<dyn Sized_> = Box::new(Item { data: &owner });
    slot
}
fn main() {
    let slot = make();
    std::process::exit(slot.size() - 4);
}
