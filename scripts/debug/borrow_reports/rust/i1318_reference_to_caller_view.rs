struct Slot<'a> { view: &'a &'a str }
fn keep<'a>(slots: &mut Vec<Slot<'a>>, text: &'a &'a str) {
    slots.push(Slot { view: text });
}
fn main() {
    let text = "abc";
    let mut slots = vec![];
    keep(&mut slots, &text);
    std::process::exit(if *slots[0].view == "abc" { 0 } else { 1 });
}
