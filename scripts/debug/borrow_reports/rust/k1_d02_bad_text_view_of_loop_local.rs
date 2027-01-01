fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn other_text() -> String { String::from("another text, which is longer than the first one was, so new storage") }
fn main() {
    let keep = long_text(); let mut v = keep.as_str(); for _ in 0..2 { let local = other_text(); v = local.as_str(); }
    std::process::exit(v.len() as i32);
}
