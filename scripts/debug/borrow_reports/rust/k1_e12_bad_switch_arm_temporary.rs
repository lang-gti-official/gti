fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn main() {
    let keep = long_text(); let mut v = keep.as_str(); match 1 { 1 => { v = long_text().as_str(); } _ => {} }
    std::process::exit(v.len() as i32 - 36);
}
