fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn other_text() -> String { String::from("another text, which is longer than the first one was, so new storage") }
fn main() {
    let mut s = long_text(); let t = s; s = other_text(); let v = s.as_str();
    std::process::exit(v.len() as i32 - 68 + t.len() as i32 - 36);
}
