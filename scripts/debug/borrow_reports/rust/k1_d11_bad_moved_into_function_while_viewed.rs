fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn sink(_: String) {}
fn main() {
    let s = long_text(); let v = s.as_str(); sink(s);
    std::process::exit(v.len() as i32 - 36);
}
