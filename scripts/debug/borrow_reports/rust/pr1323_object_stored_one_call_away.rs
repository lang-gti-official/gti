struct Slot<'a> { label: &'a str }
struct Surface<'a> { slot: *mut Slot<'a>, label: &'a str }
fn keep(surface: Surface) { unsafe { *surface.slot = Slot { label: surface.label }; } }
fn show<'a>(slot: &mut Slot<'a>, title: &'a str) { keep(Surface { slot, label: title }) }
fn main() {
    let mut slot = Slot { label: "none" };
    {
        let owner = String::from("text");
        show(&mut slot, &owner);
    }
    std::process::exit(if slot.label == "text" { 0 } else { 1 });
}
