struct Slot<'a> { label: &'a str }
fn keep<'a>(target: *mut Slot<'a>, text: &'a str) { unsafe { *target = Slot { label: text }; } }
fn main() {
    let mut slot = Slot { label: "none" };
    {
        let owner = String::from("text");
        keep(&mut slot, &owner);
    }
    std::process::exit(if slot.label == "text" { 0 } else { 1 });
}
