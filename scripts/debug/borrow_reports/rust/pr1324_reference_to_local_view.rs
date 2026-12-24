struct Slot<'a> { view: &'a &'a str }
fn keep(slots: &mut Vec<Slot<'_>>, text: &'static str) {
    let local = text;
    slots.push(Slot { view: &local });
}
fn main() {
    let mut slots = vec![];
    keep(&mut slots, "abc");
    std::process::exit(if *slots[0].view == "abc" { 0 } else { 1 });
}
