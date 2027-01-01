trait Sized_ { fn size(&self) -> i32; }
struct Item { data: i32 }
impl Sized_ for Item { fn size(&self) -> i32 { self.data } }
fn make() -> Box<dyn Sized_> {
    let slot: Box<dyn Sized_> = Box::new(Item { data: 4 });
    slot
}
fn main() {
    let slot = make();
    std::process::exit(slot.size() - 4);
}
