static mut KEPT: &str = "none";
fn store(text: &'static str) { unsafe { KEPT = text; } }
fn main() { let s = String::from("abc"); store(&s); unsafe { KEPT = "none"; } std::process::exit(unsafe { KEPT.len() } as i32 - 4); }
