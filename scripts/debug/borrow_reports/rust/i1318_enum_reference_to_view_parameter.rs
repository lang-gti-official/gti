enum Slot<'a> { Some(&'a &'a str) }
fn good(slot: &Slot) -> bool { match slot { Slot::Some(view) => **view == "abc" } }
fn keep(slots: &mut Vec<Slot<'_>>, text: &'static str) {
    slots.push(Slot::Some(&text));
}
fn main() {
    let mut slots = vec![];
    keep(&mut slots, "abc");
    std::process::exit(if good(&slots[0]) { 0 } else { 1 });
}
