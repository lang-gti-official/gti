static mut KEPT: &str = "none";
fn store(text: &str) { unsafe { KEPT = text; } }
fn main() { store("a literal"); }
