static mut KEPT: &str = "none";
fn store(text: &str) { unsafe { KEPT = text; } }
fn main() { store("a literal"); std::process::exit(unsafe { KEPT.len() } as i32 - 9); }
