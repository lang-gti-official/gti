fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn other_text() -> String { String::from("another text, which is longer than the first one was, so new storage") }
fn main() {
    let mut s = long_text(); let v = s.as_str(); let mut n = 0; for _ in 0..2 { n += v.len() as i32; s = other_text(); }
    std::process::exit(n);
}
