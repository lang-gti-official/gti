fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn main() {
    let keep = long_text(); let mut v = keep.as_str(); let some = { v = long_text().as_str(); v }.len() > 0;
    std::process::exit(if some { v.len() as i32 - 36 } else { 1 });
}
