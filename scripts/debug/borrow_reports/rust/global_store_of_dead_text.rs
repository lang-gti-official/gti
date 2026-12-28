static mut KEPT: &str = "none";
fn store(text: &'static str) { unsafe { KEPT = text; } }
fn main() { { let s = String::from("a string on the heap that is long enough"); store(&s); } std::process::exit(unsafe { KEPT.len() } as i32 - 9); }
