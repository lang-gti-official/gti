fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn other_text() -> String { String::from("another text, which is longer than the first one was, so new storage") }
fn main() {
    let n = (if yes() { long_text() } else { other_text() }).as_str().len() as i32;
    std::process::exit(n - 36);
}
