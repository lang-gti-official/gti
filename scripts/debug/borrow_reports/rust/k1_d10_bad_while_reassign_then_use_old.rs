fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn other_text() -> String { String::from("another text, which is longer than the first one was, so new storage") }
fn main() {
    let mut s = long_text(); let v = s.as_str(); let mut i = 0; while i < 2 { if i == 1 { s = other_text(); } i += v.len() as i32; }
    std::process::exit(i);
}
