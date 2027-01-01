struct Slot<'a> { view: &'a &'a str }
fn keep(slots: &mut Vec<Slot<'_>>, text: &'static str) {
    slots.push(Slot { view: &text });
}
fn main() {
    let mut slots = vec![];
    keep(&mut slots, "abc");
    std::process::exit(if *slots[0].view == "abc" { 0 } else { 1 });
}
