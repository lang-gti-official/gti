fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn other_text() -> String { String::from("another text, which is longer than the first one was, so new storage") }
fn main() {
    let outer = long_text(); let mut keep = outer.as_str(); let local = other_text(); { let mut inner = local.as_str(); std::mem::swap(&mut keep, &mut inner); }
    std::process::exit(keep.len() as i32 - 68);
}
