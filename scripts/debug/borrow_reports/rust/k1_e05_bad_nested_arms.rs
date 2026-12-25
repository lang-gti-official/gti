fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn main() {
    let keep = long_text(); let v = if yes() { if yes() { long_text().as_str() } else { keep.as_str() } } else { keep.as_str() };
    std::process::exit(v.len() as i32 - 36);
}
