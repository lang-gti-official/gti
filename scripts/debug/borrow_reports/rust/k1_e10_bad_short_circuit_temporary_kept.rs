fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn keep<'a>(into: &mut &'a str, from: &'a str) -> bool { *into = from; true }
fn main() {
    let base = long_text(); let mut v = base.as_str(); let b = yes() && keep(&mut v, long_text().as_str());
    std::process::exit(v.len() as i32 - 36 + if b { 0 } else { 1 });
}
