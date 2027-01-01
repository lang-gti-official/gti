struct Slot<'a> { label: &'a str }
fn same<'a>(target: *const Slot<'a>, text: &'a str) -> bool { unsafe { (*target).label == text } }
fn main() {
    let slot = Slot { label: "text" };
    {
        let owner = String::from("text");
        if !same(&slot, &owner) { std::process::exit(1); }
    }
    std::process::exit(if slot.label == "text" { 0 } else { 1 });
}
