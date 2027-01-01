struct Slot<'a> { view: &'a &'a str }
fn keep<'a>(slots: &mut Vec<Slot<'a>>, text: &'a &'a str) {
    slots.push(Slot { view: text });
}
fn main() {
    let mut slots = vec![];
    { let inner = "abc"; keep(&mut slots, &inner); }
    std::process::exit(if *slots[0].view == "abc" { 0 } else { 1 });
}
