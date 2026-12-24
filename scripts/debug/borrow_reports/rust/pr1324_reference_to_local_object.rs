static OWNER: i32 = 7;
#[derive(Clone, Copy)]
struct Holder<'a> { value: &'a i32 }
struct Slot<'a> { holder: &'a Holder<'a> }
fn keep(slots: &mut Vec<Slot<'_>>, source: Holder<'static>) {
    let local = source;
    slots.push(Slot { holder: &local });
}
fn main() {
    let mut slots = vec![];
    keep(&mut slots, Holder { value: &OWNER });
    std::process::exit(if *slots[0].holder.value == 7 { 0 } else { 1 });
}
