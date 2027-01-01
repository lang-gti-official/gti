static mut KEPT: &str = "none";
fn store(text: &str) { unsafe { KEPT = text; } }
fn clear() { unsafe { KEPT = "none"; } }
fn main() { store("abc"); clear(); }
