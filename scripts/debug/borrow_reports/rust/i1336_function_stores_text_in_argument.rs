struct Slot<'a> { label: &'a str }
fn keep<'a>(slot: &mut Slot<'a>, text: &'a str) { slot.label = text; }
fn main() {
    let mut slot = Slot { label: "none" };
    {
        let title = String::from("text");
        keep(&mut slot, &title);
    }
    std::process::exit(if slot.label == "text" { 0 } else { 1 });
}
