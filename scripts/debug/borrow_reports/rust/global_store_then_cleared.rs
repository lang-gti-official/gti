static mut KEPT: &str = "none";
fn store(text: &'static str) { unsafe { KEPT = text; } }
fn clear() { unsafe { KEPT = "none"; } }
fn main() { let s = String::from("abc"); store(&s); clear(); }
