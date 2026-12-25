struct Slot<'a> { label: &'a str }
fn keep<'a>(target: *mut Slot<'a>, text: &'a str) { unsafe { *target = Slot { label: text }; } }
fn main() {
    let owner = String::from("text");
    let mut slot = Slot { label: "none" };
    keep(&mut slot, &owner);
    std::process::exit(if slot.label == "text" { 0 } else { 1 });
}
