struct Slot<'a> { label: &'a str }
struct Keeper;
impl Keeper { fn new<'a>(slot: &mut Slot<'a>, text: &'a str) -> Self { slot.label = text; Keeper } }
fn main() {
    let mut slot = Slot { label: "none" };
    {
        let title = String::from("text");
        let _keeper = Keeper::new(&mut slot, &title);
    }
    std::process::exit(if slot.label == "text" { 0 } else { 1 });
}
