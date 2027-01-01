fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn main() {
    let mut all = Vec::new(); for _ in 0..2 { let local = long_text(); all.push(local.as_str()); }
    std::process::exit(all[0].len() as i32);
}
